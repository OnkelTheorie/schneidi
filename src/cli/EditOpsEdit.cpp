// SPDX-License-Identifier: AGPL-3.0-only
// schneidi-cli edit operations of the Edit page beyond the basics: titles with their full style, trim modes
// (ripple/roll/slip/slide), transitions with type and length, tracks and subtitle tracks, link/unlink, speed and
// speed ramps, markers, Media Pool organisation, copy and insert edits
#include "cli/CommandsDetail.h"

#include "core/Captions.h"
#include "core/EffectFolders.h"
#include "core/ExportCheck.h"
#include "core/Generators.h"
#include "core/I18n.h"
#include "core/Retime.h"
#include "core/ScrollTitle.h"
#include "core/SmartBins.h"
#include "core/Subtitles.h"
#include "core/TitleLookJson.h"
#include "core/Transcript.h"
#include "core/TimelineOps.h"
#include "core/TranscriptCut.h"

#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>

#include <algorithm>
#include <climits>

namespace Cli::detail {

namespace {

// ---------- styles (titles, subtitle tracks) ----------

const QString kStyleFields = "font, size, color, bold, italic, align (left|center|right), x, y, outline (true/false or width px), outline_color, "
                             "outline_width, box, box_color, box_padding. x/y move the CENTRE of the text block"
                             "; align only lines up the lines inside the block, it does not move the "
                             "block to an edge. For text at the left edge: align left and x = -(width/2) + margin + "
                             "half the text width (or check with `frames`). The outline is drawn outside the letters. "
                             "color/outline_color/box_color \"brand1\"..\"brand4\" and font \"brand1\"/\"brand2\" "
                             "take the brand kit's (see `brand`) and follow it when it changes";
// Keys applyStyle reads live in Cli::detail::kStyleKeys (CommandsDetail.h)

// "brand1".."brand4" (any case, also "brand 1"): the brand kit reference n; 0 = a fixed value
int brandRef(const QJsonValue& v, int max)
{
    const QString s = v.toString().trimmed().toLower().remove(' ');
    if (!s.startsWith("brand")) return 0;
    bool ok = false;
    const int n = s.mid(5).toInt(&ok);
    if (!ok || n < 1 || n > max)
        fail("BAD_ARGUMENT", QString("brand references go from brand1 to brand%1, got '%2'").arg(max).arg(v.toString()));
    return n;
}

// outline: true/false, or the outline's width in pixels (0 = none). Anything else is an error, not "off"
std::pair<bool, std::optional<double>> outlineOf(const QJsonObject& op)
{
    const QJsonValue v = op.value("outline");
    if (v.isBool()) return {v.toBool(), std::nullopt};
    if (!v.isDouble()) fail("BAD_ARGUMENT", "outline must be true, false or a width in pixels (colour: outline_color)");
    const double width = numberOf(op, "outline", 0, 200);
    return {width > 0, width > 0 ? std::optional<double>(width) : std::nullopt};
}

bool applyStyle(TitleStyle& t, const QJsonObject& op, const BrandKit& kit)
{
    bool any = false;
    const auto num = [&](const char* k, double* v, double lo, double hi) {
        if (!op.contains(k)) return;
        *v = numberOf(op, k, lo, hi);
        any = true;
    };
    // A brand reference keeps the stored value until the kit has that colour (Brand::resolve below)
    const auto color = [&](const char* k, QColor* v, int* ref) {
        if (!op.contains(k)) return;
        *ref = brandRef(op.value(k), BrandKit::kMaxColors);
        if (!*ref) *v = colorOf(op.value(k), k);
        any = true;
    };
    const auto flag = [&](const char* k, bool* v) {
        if (!op.contains(k)) return;
        *v = op.value(k).toBool();
        any = true;
    };
    if (op.contains("font")) {
        t.fontRef = brandRef(op.value("font"), BrandKit::kMaxFonts);
        if (!t.fontRef) t.font = op.value("font").toString();
        any = true;
    }
    num("size", &t.size, 1, 1000);
    color("color", &t.color, &t.colorRef);
    flag("bold", &t.bold);
    flag("italic", &t.italic);
    if (op.contains("align")) {
        const int a = QStringList{"left", "center", "right"}.indexOf(op.value("align").toString());
        if (a < 0) fail("BAD_ARGUMENT", "align must be left, center or right");
        t.align = a;
        any = true;
    }
    num("x", &t.posX, -10000, 10000);
    num("y", &t.posY, -10000, 10000);
    if (op.contains("outline")) {
        const auto [on, width] = outlineOf(op);
        t.outlineOn = on;
        if (width) t.outlineWidth = *width; // an outline_width beside it wins
        any = true;
    }
    color("outline_color", &t.outlineColor, &t.outlineRef);
    num("outline_width", &t.outlineWidth, 0, 200);
    flag("box", &t.boxOn);
    color("box_color", &t.boxColor, &t.boxRef);
    num("box_padding", &t.boxPad, 0, 500);
    if (any) Brand::resolve(t, kit);
    return any;
}

} // namespace

void applySubtitleStyleOverride(SubtitleStyleOverride& ov, const QJsonObject& so, const BrandKit& kit)
{
    checkObjectKeys(so, kStyleKeys, "style");
    const auto optNum = [&](const char* k, std::optional<double>& dst, double lo, double hi) {
        if (!so.contains(k)) return;
        if (so.value(k).isNull()) {
            dst.reset();
            return;
        }
        dst = numberOf(so, k, lo, hi);
    };
    const auto optColor = [&](const char* k, std::optional<QColor>& dst) {
        if (!so.contains(k)) return;
        if (so.value(k).isNull()) {
            dst.reset();
            return;
        }
        if (const int ref = brandRef(so.value(k), BrandKit::kMaxColors)) {
            if (const auto c = kit.color(ref)) dst = *c;
        } else {
            dst = colorOf(so.value(k), k);
        }
    };
    const auto optFlag = [&](const char* k, std::optional<bool>& dst) {
        if (!so.contains(k)) return;
        if (so.value(k).isNull()) {
            dst.reset();
            return;
        }
        dst = so.value(k).toBool();
    };
    if (so.contains("font")) {
        if (so.value("font").isNull()) ov.font.reset();
        else if (const int ref = brandRef(so.value("font"), BrandKit::kMaxFonts)) {
            if (const auto f = kit.font(ref)) ov.font = *f;
        } else {
            ov.font = so.value("font").toString();
        }
    }
    optNum("size", ov.size, 1, 1000);
    optColor("color", ov.color);
    optFlag("bold", ov.bold);
    optFlag("italic", ov.italic);
    if (so.contains("align")) {
        if (so.value("align").isNull()) {
            ov.align.reset();
        } else {
            const int a = QStringList{"left", "center", "right"}.indexOf(so.value("align").toString());
            if (a < 0) fail("BAD_ARGUMENT", "align must be left, center or right");
            ov.align = a;
        }
    }
    optNum("x", ov.posX, -10000, 10000);
    optNum("y", ov.posY, -10000, 10000);
    if (so.contains("outline") && !so.value("outline").isNull()) {
        const auto [on, width] = outlineOf(so);
        ov.outlineOn = on;
        if (width) ov.outlineWidth = *width;
    } else {
        optFlag("outline", ov.outlineOn);
    }
    optColor("outline_color", ov.outlineColor);
    optNum("outline_width", ov.outlineWidth, 0, 200);
    optFlag("box", ov.boxOn);
    optColor("box_color", ov.boxColor);
    optNum("box_padding", ov.boxPad, 0, 500);
}

namespace {

// Fill, 2.5D edge, shadow and glow of a title (0.19, core/TitleLookJson.h has the forms)
const QString kLookFields =
    "fill: solid (default) | gradient | texture. gradient: a list of 2..4 colors (evenly spaced, e.g. "
    "[\"#ffd200\", \"#ff3c00\"]) or {stops:[{at:0..1, color}], angle} (angle in degrees clockwise, 90 = top to bottom, "
    "the default; 0 = left to right); giving it switches fill to gradient. texture: a picture file (absolute path, e.g. "
    "from the media pool) or {path, scale (1 = as wide as the text), x, y (offset in pixels)}: the letters show the "
    "picture; switches fill to texture. edge3d: a 2.5D extruded edge {depth (pixels, default 12), angle (direction "
    "of the edge, default 45 = down right), color, light (lit from the top, default true)} or true/false. shadow: a drop "
    "shadow {x, y (offset in pixels, y down, default 6, 6), soft (blur, default 6), color, opacity (0..1, default "
    "0.6)} or true/false. glow: {radius (default 16), color, strength (0..1, default 0.5)} or true/false. A group "
    "object switches it on unless it says on:false. text3d: real 3D letters (extruded, beveled, turned, lit; replace the "
    "flat letters, the box stays) {depth (pixels, default 30), bevel (default 2, in the front color), rot_x (top away, default 15), rot_y "
    "(right side away, default -25), rot_z (clockwise), fov (degrees, default 35), distance (1 = 2D size), light_angle "
    "(-90 = from the top), light_height (degrees, default 45), side (color of walls/bevel), shine, metal (0..1)} or "
    "true/false; animated 3D text: the comp node text3d (keyframes comp.n<id>.rot_y). All off by default; outline and "
    "box stay as they are";

const QStringList kGradientKeys{"stops", "angle"};
const QStringList kGradientStopKeys{"at", "color"};
const QStringList kTextureKeys{"path", "scale", "x", "y"};
const QStringList kEdge3dKeys{"on", "depth", "angle", "color", "light"};
const QStringList kGlowKeys{"on", "radius", "color", "strength"};
const QStringList kText3dKeys{"on", "depth", "bevel", "rot_x", "rot_y", "rot_z", "fov", "distance",
                              "light_angle", "light_height", "side", "shine", "metal"};
const QStringList kAnimKeys{"type", "duration"};
const QStringList kScrollKeys{"type", "hold"};
const QStringList kCaptionWordKeys{"from", "to", "text", "speaker", "stress"};
const QStringList kSpeedRampPointKeys{"at", "speed", "smooth"};
const QStringList kMinMaxKeys{"min", "max"};
const QStringList kDateRangeKeys{"from", "to"};

void applyLook(TitleLook& look, const QJsonObject& op)
{
    if (const QJsonValue gv = op.value("gradient"); gv.isObject()) {
        const QJsonObject g = gv.toObject();
        checkObjectKeys(g, kGradientKeys, "gradient");
        const QJsonArray stops = g.value("stops").toArray();
        for (int i = 0; i < stops.size(); ++i)
            if (stops[i].isObject()) checkObjectKeys(stops[i].toObject(), kGradientStopKeys, QString("gradient.stops[%1]").arg(i));
    } else if (gv.isArray()) {
        const QJsonArray stops = gv.toArray();
        for (int i = 0; i < stops.size(); ++i)
            if (stops[i].isObject()) checkObjectKeys(stops[i].toObject(), kGradientStopKeys, QString("gradient[%1]").arg(i));
    }
    if (op.value("texture").isObject()) checkObjectKeys(op.value("texture").toObject(), kTextureKeys, "texture");
    if (op.value("edge3d").isObject()) checkObjectKeys(op.value("edge3d").toObject(), kEdge3dKeys, "edge3d");
    if (op.value("shadow").isObject()) checkObjectKeys(op.value("shadow").toObject(), kShadowKeys, "shadow");
    if (op.value("glow").isObject()) checkObjectKeys(op.value("glow").toObject(), kGlowKeys, "glow");
    if (op.value("text3d").isObject()) checkObjectKeys(op.value("text3d").toObject(), kText3dKeys, "text3d");

    QJsonObject o = op;
    if (const QJsonValue tex = op.value("texture"); tex.isString() || tex.isObject()) {
        // The picture as an absolute path (the project file stores it relative too); in a work folder only one in it
        QJsonObject t = tex.isObject() ? tex.toObject() : QJsonObject{{"path", tex.toString()}};
        if (t.contains("path")) {
            const QString given = t.value("path").toString();
            const QString path = given.isEmpty() ? given : absolute(given);
            if (path.isEmpty() || !QFileInfo(path).isFile())
                fail("BAD_ARGUMENT", QString("texture: picture file not found: '%1'").arg(given));
            t["path"] = path;
        }
        o["texture"] = t;
    }
    QString err;
    if (!TitleLookJson::read(o, look, false, &err)) fail("BAD_ARGUMENT", err);
}

// Entry/exit animation of a title (TitleStyle::enter, exit); the Inspector's duration slider has the same range
constexpr double kMaxAnimSeconds = 3;
const QString kAnimFields =
    "enter / exit: how the title comes in / goes out: 'pop' (a short scale-up 60 % -> 108 % -> 100 %), 'fade', "
    "'slide_up' (rises into place fading in; leaving: rises on fading out), 'type' (typewriter: the characters appear "
    "one by one where they stand in the finished text, a blinking cursor after them until 0.5 s after the typing; "
    "leaving: deleted backwards; a counter, a scrolling text or a shape fades instead) or 'none' (default), or "
    "{type, duration} (default 0.2s, up to 3s, e.g. '0.3s'; a progress bar only fades). Use it instead of size "
    "keyframes for pop-in titles. type_speed: characters per second for 'type' (wins over the duration, e.g. 12-15 "
    "reads like typing; 0 = spread over the duration; a typewriter wants a longer duration than 0.2s, about 1-2s). "
    "cursor: false = 'type' without the cursor (default true)";

void applyAnim(Session& s, TitleStyle& t, const QJsonObject& op)
{
    const auto one = [&](const char* key, TitleAnim* anim, double* len) {
        if (!op.contains(key)) return;
        const QJsonValue v = op.value(key);
        if (v.isObject()) checkObjectKeys(v.toObject(), kAnimKeys, QString::fromLatin1(key));
        const QJsonObject o = v.isObject() ? v.toObject() : QJsonObject{{"type", v.isBool() && !v.toBool() ? QStringLiteral("none") : v.toString()}};
        if (o.contains("type")) {
            const QString id = o.value("type").toString();
            const auto it = std::find_if(std::begin(kTitleAnims), std::end(kTitleAnims),
                                         [&](const TitleAnimInfo& a) { return id == QLatin1String(a.id); });
            if (it == std::end(kTitleAnims))
                fail("BAD_ARGUMENT", QString("%1 must be pop, fade, slide_up, type or none, got '%2'").arg(key, id));
            *anim = it->anim;
        } else if (*anim == TitleAnim::None) {
            fail("BAD_ARGUMENT", QString("%1 needs a type (pop, fade, slide_up, type or none)").arg(key));
        }
        if (o.contains("duration")) {
            const int frames = parseTime(o.value("duration"), s.format(), QString("%1.duration").arg(key));
            const double seconds = frames / std::max(1.0, s.format().rate.fps());
            if (frames <= 0 || seconds > kMaxAnimSeconds)
                fail("BAD_ARGUMENT", QString("%1.duration must be from one frame to 3s").arg(key));
            *len = seconds;
        }
    };
    one("enter", &t.enter, &t.enterLen);
    one("exit", &t.exit, &t.exitLen);
    if (op.contains("type_speed")) {
        const QJsonValue v = op.value("type_speed");
        if (!v.isDouble() || v.toDouble() < 0 || v.toDouble() > 1000)
            fail("BAD_ARGUMENT", "type_speed must be characters per second from 0 (over the duration) to 1000");
        t.typeSpeed = v.toDouble();
    }
    if (op.contains("cursor")) {
        if (!op.value("cursor").isBool()) fail("BAD_ARGUMENT", "cursor must be true or false");
        t.typeCursor = op.value("cursor").toBool();
    }
    for (TitleAnim a : {t.enter, t.exit})
        if (t.isProgress() && (a == TitleAnim::Pop || a == TitleAnim::SlideUp || a == TitleAnim::Type)
            && (op.contains("enter") || op.contains("exit"))) {
            s.notes << "a progress bar only fades: pop, slide_up and type fade it in/out";
            break;
        }
}

// Scrolling text (TitleStyle::scroll, core/ScrollTitle.h)
const QString kScrollFields =
    "scroll: 'roll' (credits: the text rises from below the picture up and out; a line with a tab or ' - ' becomes "
    "two columns, role right-aligned and name left-aligned; empty lines between blocks), 'crawl' (one line running "
    "right to left along the bottom; the lines joined) or 'none' (default), or {type, hold} (hold:true = a roll's last "
    "block, the lines after its last empty line, stops in the middle for the last 2 s). The title's length sets the "
    "speed: the text passes exactly once, a longer title scrolls slower (about 1 s per 50-80 px at 1080p reads well: "
    "20 lines of size 50 want 15-25 s). x/y move it (roll: sideways, crawl: up from the bottom), enter/exit fade it. "
    "A NEW title with a scroll starts with a thin black outline (readable over bright video; outline:false or "
    "outline_width set it yourself). Text titles only, not with text3d";

void applyScroll(Session& s, TitleStyle& t, const QJsonObject& op)
{
    if (!op.contains("scroll")) return;
    const QJsonValue v = op.value("scroll");
    if (v.isObject()) checkObjectKeys(v.toObject(), kScrollKeys, "scroll");
    const QJsonObject o = v.isObject() ? v.toObject() : QJsonObject{{"type", v.isBool() && !v.toBool() ? QStringLiteral("none") : v.toString()}};
    if (o.contains("type")) {
        const QString id = o.value("type").toString();
        const auto it = std::find_if(std::begin(kTitleScrolls), std::end(kTitleScrolls),
                                     [&](const TitleScrollInfo& i) { return id == QLatin1String(i.id); });
        if (it == std::end(kTitleScrolls)) fail("BAD_ARGUMENT", QString("scroll must be roll, crawl or none, got '%1'").arg(id));
        t.scroll = it->scroll;
    } else if (t.scroll == TitleScroll::None) {
        fail("BAD_ARGUMENT", "scroll needs a type (roll, crawl or none)");
    }
    if (o.contains("hold")) t.scrollHold = o.value("hold").toBool();
    // Only a roll holds (as the Inspector: another motion clears it, also one kept from an earlier roll)
    if (t.scrollHold && t.scroll == TitleScroll::Crawl && o.value("hold").toBool())
        s.notes << "hold is for a roll: a crawl runs out of the picture (hold left off)";
    if (t.scroll != TitleScroll::Roll) t.scrollHold = false;
    if (t.scroll == TitleScroll::None) return;
    if (t.kind != TitleKind::Text) fail("BAD_ARGUMENT", "scroll is for text titles (not counters or progress bars)");
    if (t.look.solidOn) fail("BAD_ARGUMENT", "3D letters (text3d) cannot scroll: switch text3d off or use scroll 'none'");
}

// Counter and progress bar titles (TitleKind): their own settings on top of the style
const QString kGeneratorFields =
    "kind: text (default), counter or progress. counter: from, to (numbers), decimals (0..6), prefix, suffix (e.g. "
    "\"$\", \" kills\", \"%\"), grouping (thousands separator, default true), separators (comma_point 1,234.5 | "
    "point_comma 1.234,5 | space_comma 1 234,5; a new counter gets the UI language's, stored with the project), "
    "ease (linear|in|out|in_out, default out); it counts over the title's length in the title's font, size, colour, "
    "outline and box. progress: a bar along the top or bottom edge filled in `color`, the box (box, box_color) is the "
    "track behind it; span timeline (default: fills from the timeline's start to its end wherever the title sits) or "
    "clip (fills over the title's own length); edge top (default: phone apps cover the bottom of a vertical video) or "
    "bottom; thickness, margin (distance from the edge) in pixels; rounded (ends, default true). A new progress bar "
    "without at/duration spans the whole timeline";
const QStringList kGeneratorKeys{"kind", "from", "to", "decimals", "prefix", "suffix", "grouping", "separators", "ease", "span",
                                 "edge", "thickness", "margin", "rounded"};

MotionEase easeOf(const QJsonObject& op, const char* key)
{
    const QString id = op.value(key).toString();
    for (const auto& e : kMotionEases)
        if (id == QLatin1String(e.id)) return e.ease;
    fail("BAD_ARGUMENT", QString("%1 must be linear, in, out or in_out").arg(key));
}

TitleKind titleKindOf(const QJsonObject& op)
{
    const QString id = op.value("kind").toString();
    // Shapes and drawings have ops of their own (a title op would leave them empty)
    if (id == QLatin1String("shape") || id == QLatin1String("drawing") || id == QLatin1String("code"))
        fail("BAD_ARGUMENT", QString("kind %1 has its own op: %2").arg(id, id == QLatin1String("drawing") ? QString("draw") : id));
    for (const auto& k : kTitleKinds)
        if (id == QLatin1String(k.id)) return k.kind;
    fail("BAD_ARGUMENT", "kind must be text, counter or progress (shapes have their own op: shape, drawings op draw)");
}

void applyGenerator(TitleStyle& t, const QJsonObject& op)
{
    if (op.contains("kind")) {
        const TitleKind k = titleKindOf(op);
        if (k == TitleKind::Counter && !t.isCounter()) t.numbers = Generators::numberStyleOfLanguage();
        t.kind = k;
    }
    if (op.contains("from")) t.countFrom = numberOf(op, "from", -1e12, 1e12);
    if (op.contains("to")) t.countTo = numberOf(op, "to", -1e12, 1e12);
    if (op.contains("decimals")) t.decimals = int(numberOf(op, "decimals", 0, 6));
    if (op.contains("prefix")) t.prefix = op.value("prefix").toString();
    if (op.contains("suffix")) t.suffix = op.value("suffix").toString();
    if (op.contains("grouping")) t.grouping = op.value("grouping").toBool();
    if (op.contains("separators")) {
        const QString v = op.value("separators").toString();
        const auto it = std::find_if(std::begin(kNumberStyles), std::end(kNumberStyles),
                                     [&](const NumberStyleInfo& n) { return v == QLatin1String(n.id); });
        if (it == std::end(kNumberStyles)) fail("BAD_ARGUMENT", "separators must be comma_point, point_comma or space_comma");
        t.numbers = it->style;
    }
    if (op.contains("ease")) t.countEase = easeOf(op, "ease");
    if (op.contains("span")) {
        const QString v = op.value("span").toString();
        if (v != "timeline" && v != "clip") fail("BAD_ARGUMENT", "span must be timeline or clip");
        t.span = v == "clip" ? ProgressSpan::Clip : ProgressSpan::Timeline;
    }
    if (op.contains("edge")) {
        const QString v = op.value("edge").toString();
        if (v != "top" && v != "bottom") fail("BAD_ARGUMENT", "edge must be top or bottom");
        t.barTop = v == "top";
    }
    if (op.contains("thickness")) t.barThickness = numberOf(op, "thickness", 1, 2000);
    if (op.contains("margin")) t.barMargin = numberOf(op, "margin", 0, 5000);
    if (op.contains("rounded")) t.barRound = op.value("rounded").toBool();
}

// Word caption settings of a subtitle track (CaptionStyle): mode under `modeKey` (lines|karaoke|word)
const QString kCaptionFields = "highlight (colour of the spoken word, karaoke), highlight_scale (its size, 1 = like the "
                               "others, default 1.15), max_words_per_line (0 = by width), pop_ms (pop-in of a word, "
                               "default 120, 0 = none), uppercase, shadow";
const QStringList kCaptionKeys{"highlight", "highlight_scale", "max_words_per_line", "pop_ms", "uppercase", "shadow"};

bool applyCaptions(CaptionStyle& c, const QJsonObject& op, const char* modeKey)
{
    bool any = false;
    if (op.contains(modeKey)) {
        const QString id = op.value(modeKey).toString();
        const CaptionModeInfo* m = Captions::modeInfo(id == "beat" ? QStringLiteral("word") : id);
        if (!m) fail("BAD_ARGUMENT", QString("%1 must be lines, karaoke or word, got '%2'").arg(modeKey, id));
        c.mode = m->mode;
        any = true;
    }
    if (op.contains("highlight")) c.highlight = colorOf(op.value("highlight"), "highlight"), any = true;
    if (op.contains("highlight_scale")) c.highlightScale = numberOf(op, "highlight_scale", 0.5, 3), any = true;
    if (op.contains("max_words_per_line")) c.maxWordsPerLine = int(numberOf(op, "max_words_per_line", 0, 50)), any = true;
    if (op.contains("pop_ms")) c.popMs = int(numberOf(op, "pop_ms", 0, 2000)), any = true;
    if (op.contains("uppercase")) c.uppercase = op.value("uppercase").toBool(), any = true;
    if (op.contains("shadow")) c.shadow = op.value("shadow").toBool(), any = true;
    return any;
}

} // namespace

// Clips of the video track `track` that [from, to) overlaps, by id (before a title is placed or lengthened there)
QHash<int, Clip> clipsIn(const Session& s, int track, int from, int to)
{
    QHash<int, Clip> out;
    const Timeline& tl = s.project.timeline();
    if (track < 0 || track >= tl.video.size()) return out;
    for (const Clip& c : tl.video[track].clips)
        if (c.start < to && c.end() > from) out.insert(c.id, c);
    return out;
}

static QString clipWord(const Clip& c)
{
    if (c.isAdjustment()) return QString("adjustment clip");
    if (c.isTitle() && c.title.isShape()) return QString("shape \"%1\"").arg(c.title.firstLine());
    if (c.isTitle() && c.title.isDrawing()) return QString("drawing (%1 strokes)").arg(c.title.drawing.strokes.size());
    if (c.isTitle() && c.title.isCode()) return QString("code clip \"%1\"").arg(c.title.firstLine());
    return c.isTitle() ? QString("title \"%1\"").arg(c.title.text) : QString("clip");
}

// Placing on a track overwrites what is there (like `place`); say what happened to each clip that was in the range,
// so that a second title over the first one does not silently replace it
void noteOverwritten(Session& s, int titleId, const QHash<int, Clip>& before)
{
    TrackRef ref;
    const Timeline& tl = s.project.timeline();
    const Clip* title = TimelineOps::findClip(tl, titleId, &ref);
    if (!title) return;
    QList<int> ids = before.keys();
    std::sort(ids.begin(), ids.end());
    const QString where = QString("[%1-%2) on %3").arg(title->start).arg(title->end()).arg(trackName(ref));
    const QString placed = title->isAdjustment() ? QString("adjustment clip")
                           : title->isTitle() && title->title.isShape() ? QString("shape")
                           : title->isTitle() && title->title.isDrawing() ? QString("drawing")
                           : title->isTitle() && title->title.isCode() ? QString("code clip") : QString("title");
    for (int id : ids) {
        if (id == titleId) continue;
        const Clip& old = before[id];
        const QString what = QString("%1 %2 [%3-%4)").arg(clipWord(old)).arg(id).arg(old.start).arg(old.end());
        const Clip* now = TimelineOps::findClip(tl, id);
        if (!now) s.notes << QString("overwrote %1: %2 %3 covers it completely, it was removed")
                                     .arg(what, placed, where);
        else if (now->start != old.start || now->end() != old.end())
            s.notes << QString("overwrote %1 in %2: it is now [%3-%4)").arg(what).arg(where).arg(now->start).arg(now->end());
    }
    // A clip longer than the title on both sides was split: its part after the title is a new clip
    for (const Clip& c : tl.track(ref).clips)
        if (c.id != titleId && !before.contains(c.id) && c.start == title->end())
            s.notes << QString("the part after the title continues as clip %1 [%2-%3)").arg(c.id).arg(c.start).arg(c.end());
    if (std::any_of(before.cbegin(), before.cend(), [&](const Clip& c) { return c.id != titleId && c.isTitle(); }))
        s.notes << "a track holds one clip at a time: to show two titles at once, leave out `track` (the new title "
                   "goes on a free track above) or give each its own track";
}

namespace {

void opTitle(Session& s, const QJsonObject& op)
{
    const bool created = !op.contains("clip");
    const int length = op.contains("duration") ? timeOf(s, op, "duration") : 0;
    if (op.contains("duration") && length <= 0) fail("BAD_ARGUMENT", "duration must be at least one frame");
    int id = 0;
    if (!created) {
        const Clip& c = clipOf(s, op);
        if (!c.isTitle()) fail("BAD_ARGUMENT", QString("clip %1 is not a title").arg(c.id));
        id = c.id;
        checkFrameLimit(qint64(c.start) + length, "title");
        if (length > c.length()) {
            TrackRef ref;
            TimelineOps::findClip(s.project.timeline(), id, &ref);
            const QHash<int, Clip> before = clipsIn(s, ref.index, c.end(), c.start + length);
            s.editor.setTitleLength(id, length);
            noteOverwritten(s, id, before);
        } else if (length > 0) {
            s.editor.setTitleLength(id, length);
        }
    } else {
        // Placed with its final length: only [at, at + duration) changes on the track
        // A progress bar without a place spans the whole timeline (Editor::addTitle)
        const bool wholeTimeline = op.value("kind").toString() == "progress" && !op.contains("at") && length <= 0;
        const int at = wholeTimeline ? 0 : timeOf(s, op, "at", 0);
        const int track = op.contains("track") ? parseTrack(op.value("track")) : -1;
        checkFrameLimit(qint64(std::max(0, at)) + (length > 0 ? length : 5 * s.project.fps()), "title");
        const QHash<int, Clip> before =
            clipsIn(s, track, std::max(0, at), std::max(0, at) + (length > 0 ? length : 5 * s.project.fps()));
        s.selection.clear();
        s.editor.addTitle(at, track, length, op.contains("kind") ? titleKindOf(op) : TitleKind::Text);
        if (s.selection.ids().isEmpty()) fail("FAILED", "could not place the title (locked track?)");
        id = *s.selection.ids().begin();
        noteOverwritten(s, id, before);
    }
    TitleStyle style = TimelineOps::findClip(s.project.timeline(), id)->title;
    if (created && style.kind == TitleKind::Text) style.text = "Title";
    if (op.contains("text")) style.text = op.value("text").toString();
    applyStyle(style, op, s.project.effectiveBrand());
    applyGenerator(style, op);
    applyLook(style.look, op);
    applyAnim(s, style, op);
    applyScroll(s, style, op);
    // A new roll or crawl starts with the thin outline (ScrollTitle::newScrollLook), unless the op sets the outline
    if (created && style.scroll != TitleScroll::None && !op.contains("outline") && !op.contains("outline_width")
        && !op.contains("outline_color")) {
        ScrollTitle::newScrollLook(style, s.project.timelineFormat());
    }
    s.editor.modifyClips({id}, "Title", [&](Clip& c) {
        c.title = style;
        Brand::resolve(c, s.project.effectiveBrand()); // a brand text colour ends a colour animation
    });
}

// ---------- adjustment ----------

// An adjustment clip: no picture of its own, its effects/transform/opacity work on every video track below it
void opAdjustment(Session& s, const QJsonObject& op)
{
    const int length = op.contains("duration") ? timeOf(s, op, "duration") : 5 * s.project.fps();
    if (length <= 0) fail("BAD_ARGUMENT", "duration must be at least one frame");
    const int at = std::max(0, timeOf(s, op, "at", 0));
    const int track = op.contains("track") ? parseTrack(op.value("track")) : -1;
    checkFrameLimit(qint64(at) + length, "adjustment clip");
    const QHash<int, Clip> before = clipsIn(s, track, at, at + length);
    s.selection.clear();
    s.editor.addAdjustment(at, track, length);
    if (s.selection.ids().isEmpty()) fail("FAILED", "could not place the adjustment clip (locked track?)");
    const int id = *s.selection.ids().begin();
    noteOverwritten(s, id, before);
    TrackRef ref;
    TimelineOps::findClip(s.project.timeline(), id, &ref);
    for (int i = 0; track < 0 && i < ref.index; ++i)
        for (const Clip& c : s.project.timeline().video[i].clips)
            if (c.isTitle() && c.start < at + length && c.end() > at)
                s.notes << QString("the adjustment clip on %1 is above title %2, so it also changes the title (no free "
                                   "track between the pictures and the title)").arg(trackName(ref)).arg(c.id);
    s.notes << QJsonObject{{"adjustment", id}};
}

// ---------- trim ----------

void opTrim(Session& s, const QJsonObject& op)
{
    const Clip& c = clipOf(s, op);
    const QString mode = op.value("mode").toString("normal");
    const QString edgeName = op.value("edge").toString("end");
    if (edgeName != "start" && edgeName != "end") fail("BAD_ARGUMENT", "edge must be 'start' or 'end'");
    const TimelineOps::Edge edge = edgeName == "start" ? TimelineOps::Edge::Start : TimelineOps::Edge::End;
    const QJsonValue by = op.value("by");
    int delta = parseSignedTime(by, s.format(), "by");
    if (mode == "normal") {
        if (op.contains("to")) delta = timeOf(s, op, "to") - (edge == TimelineOps::Edge::Start ? c.start : c.end());
        const int id = c.id, startBefore = c.start, endBefore = c.end();
        s.editor.trimClip(id, edge, delta, op.value("overwrite").toBool());
        // Less than asked (or nothing): say why instead of an empty answer (03-#1, 12-B8)
        TrackRef where;
        const Timeline& tl = s.project.timeline();
        const Clip* after = TimelineOps::findClip(tl, id, &where);
        if (!after || delta == 0) return;
        const bool start = edge == TimelineOps::Edge::Start;
        const int moved = start ? after->start - startBefore : after->end() - endBefore;
        if (moved == delta) return;
        const bool grows = start ? delta < 0 : delta > 0;
        QString why = "a clip keeps at least one frame";
        if (grows) {
            const int from = start ? startBefore + delta : endBefore, to = start ? startBefore : endBefore + delta;
            int blocker = 0;
            for (const Clip& o : tl.track(where).clips)
                if (o.id != id && o.start < to && o.end() > from) blocker = o.id;
            why = blocker ? QString("clip %1 is in the way (overwrite:true trims over it)").arg(blocker)
                          : QString("the file has no more material %1 the clip").arg(start ? "before" : "after");
        }
        s.notes << QString("trim: clip %1's %2 moved %3 of %4 frames: %5")
                       .arg(id).arg(edgeName).arg(moved).arg(delta).arg(why);
        return;
    }
    TimelineOps::TrimKind kind;
    if (mode == "ripple") kind = TimelineOps::TrimKind::Ripple;
    else if (mode == "roll") kind = TimelineOps::TrimKind::Roll;
    else if (mode == "slip") kind = TimelineOps::TrimKind::Slip;
    else if (mode == "slide") kind = TimelineOps::TrimKind::Slide;
    else fail("BAD_ARGUMENT", "mode must be normal, ripple, roll, slip or slide");
    if (op.contains("to")) {
        if (kind == TimelineOps::TrimKind::Slip) fail("BAD_ARGUMENT", "slip moves the content: use 'by' (frames)");
        const int from = kind == TimelineOps::TrimKind::Slide ? c.start : (edge == TimelineOps::Edge::Start ? c.start : c.end());
        delta = timeOf(s, op, "to") - from;
    }
    const TimelineOps::TrimEdit e = s.editor.trimEdit(kind, c.id, edge);
    if (e.isNull()) fail("FAILED", QString("cannot %1 here (roll needs a neighbouring clip at the cut)").arg(mode));
    const int clamped = s.editor.clampTrimEdit(e, delta);
    s.editor.applyTrimEdit(e, clamped);
    if (clamped != delta)
        s.notes << QString("trim (%1): moved %2 of %3 frames (as far as the file's material and the neighbours allow)")
                       .arg(mode).arg(clamped).arg(delta);
}

// ---------- transitions ----------

TransitionStyle parseTransitionStyle(const QJsonObject& op, TransitionStyle st)
{
    if (op.contains("type")) {
        const QString id = op.value("type").toString();
        const auto it = std::find_if(std::begin(kTransitionTypes), std::end(kTransitionTypes),
                                     [&](const TransitionTypeInfo& i) { return id == QLatin1String(i.id); });
        if (it == std::end(kTransitionTypes))
            fail("BAD_ARGUMENT", "type must be cross_dissolve, dip_color, wipe_right, wipe_left, wipe_down, wipe_up, luma, "
                                 "push_right, push_left, push_down, push_up, whip_right, whip_left, whip_down, whip_up, impact, "
                                 "zoom_in, zoom_out, spin_right, spin_left or glitch");
        // A whip, zoom or spin is a fast move: eased in and out unless told otherwise
        if (it->type != st.type && TransitionStyle{it->type}.hasBlur() && !op.contains("ease")) st.ease = MotionEase::InOut;
        st.type = it->type;
    }
    if (op.contains("ease")) st.ease = easeOf(op, "ease");
    if (op.contains("blur")) st.blur = numberOf(op, "blur", 0, 100);
    if (op.contains("align")) {
        const int a = QStringList{"center", "start", "end"}.indexOf(op.value("align").toString());
        if (a < 0) fail("BAD_ARGUMENT", "align must be center, start or end (of the cut)");
        st.align = TransitionAlign(a);
    }
    if (op.contains("color")) st.color = colorOf(op.value("color"), "color");
    if (op.contains("softness")) st.softness = numberOf(op, "softness", 0, 100);
    if (op.contains("border")) st.border = numberOf(op, "border", 0, 1000);
    if (op.contains("border_color")) st.borderColor = colorOf(op.value("border_color"), "border_color");
    if (op.contains("invert")) st.invert = op.value("invert").toBool();
    if (op.contains("audio_curve")) {
        const QString id = op.value("audio_curve").toString();
        const auto it = std::find_if(std::begin(kAudioCurves), std::end(kAudioCurves),
                                     [&](const AudioCurveInfo& i) { return id == QLatin1String(i.id); });
        if (it == std::end(kAudioCurves)) fail("BAD_ARGUMENT", "audio_curve must be plus3, zero or minus3");
        st.audio = it->curve;
    }
    if (op.contains("luma")) {
        // Built-in name (`effects` lists them), a file in the effects folder or any image file
        const QString path = findAsset(Asset::Luma, op.value("luma").toString());
        st.luma = path;
        if (!op.contains("type")) st.type = TransitionType::Luma;
    }
    return st;
}

void opTransition(Session& s, const QJsonObject& op)
{
    Editor& ed = s.editor;
    const Timeline& cur = s.project.timeline();
    std::optional<TrackKind> only;
    if (op.contains("kind")) {
        const QString k = op.value("kind").toString();
        if (k != "video" && k != "audio") fail("BAD_ARGUMENT", "kind must be 'video' or 'audio'");
        only = k == "audio" ? TrackKind::Audio : TrackKind::Video;
    }
    // The style first: a bad type at a cut without spare material was answered "no spare material" (12-B7). Given, it
    // decides the default length and whether the cut needs spare material (hits do not)
    std::optional<TransitionStyle> wanted;
    if (!op.value("remove").toBool()) {
        const TransitionStyle st = parseTransitionStyle(op, TransitionStyle{});
        if (op.contains("type") || op.contains("luma")) wanted = st;
    }
    // Which transitions: both edges of the clips, or the cut nearest to `at` (on every track)
    QSet<int> clips;
    int cut = -1;
    if (op.contains("clips") || op.contains("clip")) {
        const QVector<int> ids = clipIds(s, op);
        clips = QSet<int>(ids.begin(), ids.end());
    } else {
        const int at = timeOf(s, op, "at");
        // A cut (a clip ends where the next starts) within half a second of `at`; a lone clip edge (fade from or to
        // black: the timeline start, before a gap) only exactly there - at:5 faded the timeline start in (12-B7)
        const int near = std::max(1, int(std::lround(s.format().rate.fps() / 2)));
        int edge = -1;
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
            for (const Track& t : cur.tracks(k)) {
                if (t.locked || (only && k != *only)) continue;
                QSet<int> starts;
                for (const Clip& c : t.clips) starts.insert(c.start);
                for (const Clip& c : t.clips) {
                    if (starts.contains(c.end()) && std::abs(c.end() - at) <= near
                        && (cut < 0 || std::abs(c.end() - at) < std::abs(cut - at)))
                        cut = c.end();
                    for (int f : {c.start, c.end()})
                        if (edge < 0 || std::abs(f - at) < std::abs(edge - at)) edge = f;
                }
            }
        if (cut < 0 && edge == at) cut = edge;
        if (cut < 0 && edge < 0) fail("FAILED", "no cut there (empty timeline?)");
        if (cut < 0)
            fail("BAD_ARGUMENT", QString("no cut at %1 (the nearest clip edge is %2; at finds a cut within half a "
                                         "second, a clip's lone edge - a fade from or to black - only exactly)")
                                     .arg(tc(at, s.format()), tc(edge, s.format())));
    }
    // Clips ending/starting at the cut (trim:true may move it)
    QSet<int> endsAt, startsAt;
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (const Track& t : cur.tracks(k))
            for (const Clip& c : t.clips) {
                if (cut >= 0 && c.end() == cut) endsAt.insert(c.id);
                if (cut >= 0 && c.start == cut) startsAt.insert(c.id);
            }
    const auto spans = [&] {
        QVector<TimelineOps::TransitionSpan> out;
        const Timeline& tl = s.project.timeline();
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio}) {
            if (only && k != *only) continue;
            for (int i = 0; i < tl.tracks(k).size(); ++i)
                for (const auto& sp : ed.transitions({k, i}))
                    if (clips.isEmpty() ? endsAt.contains(sp.leftId) || startsAt.contains(sp.rightId)
                                        : clips.contains(sp.leftId) || clips.contains(sp.rightId))
                        out << sp;
        }
        return out;
    };
    if (op.value("remove").toBool()) {
        for (const auto& sp : spans()) ed.removeTransition(sp.leftId, sp.rightId);
        return;
    }
    const bool trim = op.value("trim").toBool();
    // The wanted length and alignment go in right away: trim:true takes off only the frames missing for them
    const int length = op.contains("length") ? spanOf(s, op, "length") : 0;
    if (op.contains("length") && length <= 0)
        fail("BAD_ARGUMENT", "length must be at least 1 frame (remove:true takes a transition off)");
    // Longer than a clip it joins: it cannot fit (12-B7: 10 s on two 4 s clips was accepted with trim:true)
    if (length > 0)
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio}) {
            if (only && k != *only) continue;
            for (const Track& t : cur.tracks(k))
                for (const Clip& c : t.clips)
                    if ((clips.isEmpty() ? endsAt.contains(c.id) || startsAt.contains(c.id) : clips.contains(c.id))
                        && length > c.length())
                        fail("BAD_ARGUMENT", QString("length %1 frames is longer than clip %2 (%3 frames)")
                                                 .arg(length).arg(c.id).arg(c.length()));
        }
    QHash<QPair<int, int>, TransitionStyle> had;
    for (const auto& sp : spans()) had.insert({sp.leftId, sp.rightId}, sp.style);
    std::optional<TransitionAlign> align;
    if (op.contains("align")) {
        const int a = QStringList{"center", "start", "end"}.indexOf(op.value("align").toString());
        if (a >= 0) align = TransitionAlign(a); // a bad name fails in parseTransitionStyle
    }
    QVector<QPair<int, int>> lacking;
    if (clips.isEmpty()) {
        s.selection.clear();
        lacking = ed.addTransitions(cut, wanted, only, trim, length, align);
    } else {
        s.selection.set(clips);
        lacking = ed.addTransitions(0, wanted, only, trim, length, align);
        s.selection.clear();
    }
    QVector<TimelineOps::TransitionSpan> found = spans();
    if (found.isEmpty())
        fail("FAILED", lacking.isEmpty() || trim ? "no transition possible there"
                                                 : "no spare material at the cut ('trim':true shortens the clips so it fits)");
    // At a cut: the tracks that cut there get the dissolve; a track whose clip only ends or starts there (a title
    // ending at the same moment) does not also fade to black (12-B7, transition at:24s faded the V2 title out)
    if (clips.isEmpty() && std::any_of(found.begin(), found.end(), [](const auto& sp) { return sp.isDissolve(); })) {
        QVector<TimelineOps::TransitionSpan> kept;
        for (const auto& sp : found) {
            if (!sp.isDissolve() && !had.contains({sp.leftId, sp.rightId})) ed.removeTransition(sp.leftId, sp.rightId);
            else kept << sp;
        }
        found = kept;
    }
    for (const auto& sp : found) {
        if (TimelineOps::isLocked(s.project.timeline(), sp.leftId ? sp.leftId : sp.rightId)) continue;
        TransitionStyle base = had.value({sp.leftId, sp.rightId}); // (addTransitions has set the type already)
        base.align = sp.style.align;
        const TransitionStyle st = parseTransitionStyle(op, base);
        if (st != sp.style && !ed.setTransitionStyle(sp.leftId, sp.rightId, st))
            fail("FAILED", "no spare material at the cut for that ('trim':true shortens the clips so it fits)");
        if (length > 0) ed.setTransitionLength(sp.leftId, sp.rightId, length);
    }
}

// ---------- tracks ----------

void opTrack(Session& s, const QJsonObject& op)
{
    Editor& ed = s.editor;
    const QString name = op.value("track").toString().trimmed().toUpper();
    if (name.startsWith("ST") && name.size() > 2 && name.mid(2).toInt() > 0) { // ST1 (not a track named "Stimme")
        // Subtitle track: name, visible (one at a time), lock, style
        const int index = name.mid(2).toInt() - 1;
        if (index < 0 || index >= s.project.timeline().subtitles.size()) fail("NOT_FOUND", "no subtitle track " + name);
        const SubtitleTrack& t = s.project.timeline().subtitles[index];
        if (op.contains("name")) ed.renameSubtitleTrack(index, op.value("name").toString());
        if (op.contains("enabled")) ed.setSubtitleTrackEnabled(index, op.value("enabled").toBool());
        if (op.contains("lock") && op.value("lock").toBool() != t.locked) ed.toggleSubtitleTrackLock(index);
        TitleStyle style = s.project.timeline().subtitles[index].style;
        if (applyStyle(style, op, s.project.effectiveBrand())) ed.setSubtitleStyle(index, "Subtitle style", [&](TitleStyle& x) { x = style; });
        CaptionStyle captions = s.project.timeline().subtitles[index].captions;
        if (applyCaptions(captions, op, "captions")) ed.setSubtitleCaptions(index, captions);
        return;
    }
    TrackKind k = TrackKind::Video;
    const int index = parseTrackIn(s.project.timeline(), op.value("track"), &k);
    if (index >= s.project.timeline().tracks(k).size()) fail("NOT_FOUND", "no track " + name);
    TrackRef ref{k, index};
    const auto state = [&] { return s.project.timeline().track(ref); };
    if (op.contains("name")) ed.renameTrack(ref, op.value("name").toString());
    if (op.contains("color")) {
        const QString c = op.value("color").toString();
        if (!c.isEmpty() && !trackColorInfo(c)) {
            QStringList ids;
            for (const auto& i : kTrackColors) ids << i.id;
            fail("BAD_ARGUMENT", "color must be one of " + ids.join(", ") + " or \"\"");
        }
        ed.setTrackColor(ref, c);
    }
    if (op.contains("mute") && op.value("mute").toBool() != state().muted) ed.toggleTrackMute(ref);
    if (op.contains("hidden") && op.value("hidden").toBool() != state().hidden) ed.toggleTrackHidden(ref);
    if (op.contains("move_to")) {
        TrackKind k2 = k;
        const int to = parseTrack(op.value("move_to"), &k2);
        if (k2 != k || to >= s.project.timeline().tracks(k).size()) fail("BAD_ARGUMENT", "move_to must be an existing track of the same kind");
        const QVector<Track> before = s.project.timeline().tracks(k);
        ed.moveTrack(k, index, to);
        // The lock below is for the moved track: at `index` now lies another one
        if (s.project.timeline().tracks(k) != before) ref.index = std::clamp(to, 0, int(before.size()) - 1);
    }
    if (op.contains("lock") && op.value("lock").toBool() != state().locked) ed.toggleTrackLock(ref); // last: blocks the rest
}

// Word captions from the transcript: a new subtitle track with word times, shown as karaoke or word by word
void opCaptions(Session& s, const QJsonObject& op)
{
    const QString style = op.value("style").toString("karaoke");
    CaptionStyle captions;
    captions.mode = CaptionMode::Karaoke;
    applyCaptions(captions, op, "style");
    QVector<TranscriptCut::Word> words;
    int track = -1; // the words' audio track, if named
    // Speakers only when told (speakers, or words with a speaker): the transcripts of two audio tracks are one track
    // of captions as before 25.11.
    bool bySpeaker = op.contains("speakers");
    if (op.contains("words")) {
        // Word times given (e.g. `transcribe` with words:true: timeline frames)
        const QJsonArray arr = op.value("words").toArray();
        for (int i = 0; i < arr.size(); ++i) {
            const QString where = QString("words[%1]").arg(i);
            if (!arr[i].isObject()) fail("BAD_ARGUMENT", where + ": must be an object {from, to, text, speaker?, stress?}");
            const QJsonObject o = arr[i].toObject();
            checkObjectKeys(o, kCaptionWordKeys, where, kRangeExtraKeys);
            if (!o.contains("from")) fail("BAD_ARGUMENT", QString("%1: missing 'from'").arg(where));
            TranscriptCut::Word w;
            w.from = timeValue(s, o.value("from"), where + ".from");
            w.to = w.spokenTo = std::max(w.from + 1, o.contains("to") ? timeValue(s, o.value("to"), where + ".to") : w.from + 1);
            w.text = o.value("text").toString().trimmed();
            w.track = o.value("speaker").toInt(0); // (a caption never mixes two speakers' words)
            if (o.contains("stress") && !o.value("stress").isNull()) {
                if (!o.value("stress").isBool()) fail("BAD_ARGUMENT", where + ".stress must be true or false");
                w.stress = o.value("stress").toBool();
            }
            bySpeaker = bySpeaker || o.contains("speaker");
            if (!w.text.isEmpty()) words << w;
        }
        std::stable_sort(words.begin(), words.end(), [](const auto& a, const auto& b) { return a.from < b.from; });
    } else {
        // The transcripts of the media files (Transcript panel), following trims and speed changes of the clips
        if (op.contains("track")) {
            TrackKind k = TrackKind::Audio;
            track = parseTrack(op.value("track"), &k);
            if (k != TrackKind::Audio) fail("BAD_ARGUMENT", "track must be an audio track (A1 …)");
        }
        const Timeline& tl = s.project.timeline();
        words = TranscriptCut::timelineWords(tl, s.project.media(), s.project.frameRate(), track, true);
        if (!bySpeaker)
            for (TranscriptCut::Word& w : words) w.track = 0; // (an audio track is no speaker)
        if (words.isEmpty()) {
            QStringList missing;
            for (const auto& [path, stream] : TranscriptCut::missingTranscripts(tl, s.project.media(), track))
                missing << QFileInfo(path).fileName();
            fail("NO_TRANSCRIPT", missing.isEmpty()
                                      ? QString("no spoken words on the timeline")
                                      : "no transcript for " + missing.join(", ")
                                            + ": run `transcribe` on the project with words:true and pass its words "
                                              "here, or transcribe in the app's Transcript panel");
        }
    }
    if (op.contains("from") || op.contains("to")) {
        const int from = timeOf(s, op, "from", 0), to = timeOf(s, op, "to", INT_MAX);
        words.removeIf([&](const TranscriptCut::Word& w) { return w.from < from || w.from >= to; });
    }
    if (op.contains("stress") && !op.value("stress").isNull()) {
        if (!op.value("stress").isArray()) fail("BAD_ARGUMENT", "'stress' must be a list of words to emphasize");
        QStringList stressWords;
        const QJsonArray sa = op.value("stress").toArray();
        for (int i = 0; i < sa.size(); ++i) {
            if (!sa[i].isString() || sa[i].toString().trimmed().isEmpty())
                fail("BAD_ARGUMENT", QString("stress[%1] must be a non-empty word string").arg(i));
            stressWords << sa[i].toString().trimmed();
        }
        Captions::applyStressWords(words, stressWords);
    }
    Captions::Options o;
    const double fps = s.project.frameRate();
    o.maxWords = op.contains("max_words") ? int(numberOf(op, "max_words", 1, 50)) : style == "word" || style == "beat" ? 3 : 4;
    o.maxGapFrames = int(std::lround(0.6 * fps));
    o.minFrames = int(std::lround(0.4 * fps));
    if (op.contains("beats")) {
        for (const QJsonValue& v : op.value("beats").toArray()) o.beats << parseTime(v, s.format(), "beats");
        std::sort(o.beats.begin(), o.beats.end());
    } else if (op.contains("bpm")) {
        // A regular grid from first_beat on (to the end of the words)
        const double period = 60.0 * fps / numberOf(op, "bpm", 20, 400);
        const double first = timeOf(s, op, "first_beat", 0);
        const int last = words.isEmpty() ? 0 : words.last().spokenTo + int(period) * int(words.size());
        for (double b = first; b <= last; b += period) o.beats << int(std::lround(b));
    }
    // No caption over a cut between clips, none on into the next clip (the words' track, else the clips with a
    // picture or every audible track: Transcript::cutFrames)
    o.cuts = Transcript::cutFrames(s.project.timeline(), -1, INT_MAX, track >= 0 ? QVector<int>{track} : QVector<int>{});
    if (style == "beat" && o.beats.isEmpty())
        fail("BAD_ARGUMENT", "style 'beat' needs beats ([times] from `beats` with beats:true) or bpm (+ first_beat)");
    // A cue the next cut leaves under 0.25 s: joined to the one before when heard 0.12 s, else dropped
    o.minAtCutFrames = int(std::lround(0.25 * fps));
    o.heardFrames = int(std::lround(0.12 * fps));
    o.bySpeaker = bySpeaker;
    QVector<int> speakers;
    for (const TranscriptCut::Word& w : std::as_const(words))
        if (!speakers.contains(w.track)) speakers << w.track;
    std::sort(speakers.begin(), speakers.end());
    const auto beatNote = [&] {
        if (style == "beat" && words.size() > o.beats.size())
            s.notes << QString("only %1 of %2 words got a beat (the beats ended)").arg(o.beats.size()).arg(words.size());
    };
    if (bySpeaker && speakers.size() > 1) {
        // Several speakers: a track each, all shown at once - everyone's words at their own time, a speaker above the
        // lines they talk over, each in their own colour
        const QJsonArray names = op.value("speakers").toArray();
        const QSize size = s.project.timelineFormat().size();
        TitleStyle text = Captions::defaultStyle(size, captions.mode);
        applyStyle(text, op, s.project.effectiveBrand());
        QVector<SubtitleTrack> lanes;
        for (const int k : std::as_const(speakers)) {
            QVector<TranscriptCut::Word> own;
            for (const TranscriptCut::Word& w : std::as_const(words))
                if (w.track == k) own << w;
            SubtitleTrack t;
            QString name = k >= 0 && k < names.size() ? names[k].toString().simplified() : QString();
            if (name.isEmpty()) name = T("Sprecher %1").arg(k + 1);
            // The op's name before the speaker's
            const QString given = op.value("name").toString().simplified();
            t.name = given.isEmpty() ? name : QString("%1 – %2").arg(given, name);
            t.style = text;
            t.captions = captions;
            const QColor colour = Captions::speakerColor(int(lanes.size()), captions.highlight);
            t.captions.highlight = colour;
            // Without a highlighted word (word by word, lines) the text itself tells the speakers apart
            if (captions.mode != CaptionMode::Karaoke && !lanes.isEmpty()) t.style.color = colour;
            t.cues = Captions::fromWords(own, o);
            if (!t.cues.isEmpty()) lanes << t;
        }
        if (lanes.isEmpty()) fail("NO_SPEECH", "no words to make captions of");
        Captions::stackLanes(lanes, [&](const SubtitleTrack& st, const SubtitleCue& cue) {
            return ExportCheck::subtitleCueBlock(st, cue.text, size.width(), size.height()).height();
        });
        s.editor.addCaptionTracks(lanes);
        beatNote();
        return;
    }
    const QVector<SubtitleCue> cues = Captions::fromWords(words, o);
    if (cues.isEmpty()) fail("NO_SPEECH", "no words to make captions of");
    const int index = s.editor.addCaptions(cues, op.value("name").toString(), captions);
    TitleStyle text = s.project.timeline().subtitles[index].style;
    if (applyStyle(text, op, s.project.effectiveBrand())) s.editor.setSubtitleStyle(index, "Subtitle style", [&](TitleStyle& x) { x = text; });
    beatNote();
}

void opAddSubtitleTrack(Session& s, const QJsonObject& op)
{
    if (op.contains("copy_from")) {
        const Timeline& tl = s.project.timeline();
        const int src = parseSubtitleTrack(op.value("copy_from"));
        if (src < 0 || src >= tl.subtitles.size())
            fail("NOT_FOUND", QString("no subtitle track %1").arg(op.value("copy_from").toVariant().toString()));
        SubtitleTrack copy = tl.subtitles[src];
        if (op.contains("name")) copy.name = op.value("name").toString();
        s.editor.addSubtitleTrack(copy, T("Untertitelspur kopieren"));
        return;
    }
    const int index = s.editor.addSubtitleTrack();
    if (op.contains("name")) s.editor.renameSubtitleTrack(index, op.value("name").toString());
}

// ---------- link ----------

void opLink(Session& s, const QJsonObject& op, bool link)
{
    const QVector<int> ids = s.editor.editable(clipIds(s, QJsonObject{{"clips", op.value("clips")}, {"linked", link ? false : true}}));
    if (link && ids.size() < 2) fail("BAD_ARGUMENT", "link needs at least two clips");
    s.editor.setLinked(ids, link, link ? "Link clips" : "Unlink clips"); // kill feed copies keep following
}

// ---------- group ----------

// Clip groups: group the named clips (their linked partners too unless linked:false) as one new group; ungroup
// dissolves the groups of the named clips or the group ids given
void opGroup(Session& s, const QJsonObject& op)
{
    if (op.contains("name") && !op.value("name").isString()) fail("BAD_ARGUMENT", "'name' must be a string");
    if (const QString name = op.value("name").toString().trimmed(); name.size() > Editor::kGroupNameMax)
        fail("BAD_ARGUMENT", QString("'name' is %1 characters long; at most %2 (as in the app)")
                                 .arg(name.size())
                                 .arg(Editor::kGroupNameMax));
    const QVector<int> named = s.editor.clipIdsOf([&] {
        const QVector<int> v = clipIds(s, op, true);
        return QSet<int>(v.begin(), v.end());
    }());
    const QVector<int> ids = s.editor.editable(named);
    QJsonArray locked; // the named clips on locked tracks: left out (a locked track does not change)
    const QJsonValue given = op.contains("clips") ? op.value("clips") : op.value("clip");
    for (const QJsonValue& v : given.isArray() ? given.toArray() : QJsonArray{given})
        if (const int id = v.toInt(); v.isDouble() && TimelineOps::isLocked(s.project.timeline(), id)) locked << id;
    if (!locked.isEmpty())
        s.notes << QString("group: clips %1 lie on locked tracks and were left out (unlock the track to group them)")
                       .arg(QString::fromUtf8(QJsonDocument(locked).toJson(QJsonDocument::Compact)));
    if (ids.size() < 2) fail("BAD_ARGUMENT", "group needs at least two clips (not subtitles, not on locked tracks)");
    const QVector<int> before = TimelineOps::groupsOf(s.project.timeline(), ids);
    const int group = s.editor.groupClips(ids, op.value("name").toString());
    if (!group) fail("FAILED", "the clips could not be grouped");
    QJsonArray left;
    for (int g : before)
        if (g != group) left << g;
    if (!left.isEmpty())
        s.notes << QString("group: the clips left their groups %1 (a group of one clip is none)")
                       .arg(QString::fromUtf8(QJsonDocument(left).toJson(QJsonDocument::Compact)));
    QJsonArray members;
    for (int id : ids) members << id;
    s.notes << QString("group: clips %1 are group %2")
                   .arg(QString::fromUtf8(QJsonDocument(members).toJson(QJsonDocument::Compact)))
                   .arg(group);
}

void opUngroup(Session& s, const QJsonObject& op)
{
    const bool byClips = op.contains("clips") || op.contains("clip");
    if (byClips && op.contains("group"))
        fail("BAD_ARGUMENT", "give either 'clips' (their groups are dissolved) or 'group' (group ids), not both");
    if (!byClips && !op.contains("group"))
        fail("BAD_ARGUMENT", "missing 'clips' or 'group' (the clips whose groups to dissolve, or group ids)");
    const Timeline& tl = s.project.timeline();
    QVector<int> groups;
    if (op.contains("group")) {
        QSet<int> exist; // the timeline's groups
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
            for (const Track& t : tl.tracks(k))
                for (const Clip& c : t.clips)
                    if (c.groupId) exist.insert(c.groupId);
        const QJsonValue v = op.value("group");
        for (const QJsonValue& g : v.isArray() ? v.toArray() : QJsonArray{v}) {
            if (!g.isDouble() || g.toInt() <= 0 || g.toDouble() != g.toInt())
                fail("BAD_ARGUMENT", QString("'group' takes group ids (numbers, as `info` lists them), not %1")
                                         .arg(QString::fromUtf8(QJsonDocument(QJsonArray{g}).toJson(QJsonDocument::Compact))));
            if (!exist.contains(g.toInt()))
                fail("NOT_FOUND", QString("no such group: %1 (`info` lists the timeline's groups)").arg(g.toInt()));
            groups << g.toInt();
        }
    } else {
        QJsonObject alone = op;
        alone["linked"] = false;
        groups = TimelineOps::groupsOf(tl, clipIds(s, alone, true));
        if (groups.isEmpty()) { // nothing to dissolve: done, said (the clips are as asked)
            s.notes << "ungroup: none of the clips is in a group - nothing changed";
            return;
        }
    }
    if (s.editor.ungroup(groups) == 0)
        s.notes << "ungroup: the groups' clips all lie on locked tracks - nothing changed (unlock the tracks)";
}

// ---------- speed ----------

void opSpeed(Session& s, const QJsonObject& op)
{
    QVector<int> ids;
    if (op.value("freeze").toBool() && !op.contains("linked")) {
        // A freeze frame stops the named pictures; their linked sound keeps playing in sync (the clip keeps its
        // length). linked:true freezes the sound too (a frozen sound clip is silent)
        QJsonObject alone = op;
        alone["linked"] = false;
        const Timeline& tl = s.project.timeline();
        for (int id : clipIds(s, alone))
            if (TrackRef r; TimelineOps::findClip(tl, id, &r) && r.kind == TrackKind::Video) ids << id;
        if (ids.isEmpty())
            fail("BAD_ARGUMENT", "freeze stops a picture: name a video clip (silence: {op:'disable', clips})");
        QJsonArray sound;
        for (int id : s.editor.withLinked(ids))
            if (TrackRef r; !ids.contains(id) && TimelineOps::findClip(tl, id, &r) && r.kind == TrackKind::Audio) sound << id;
        if (!sound.isEmpty())
            s.notes << QString("freeze: picture only; the linked sound %1 keeps playing in sync (linked:true freezes it "
                               "too = silent)")
                           .arg(QString::fromUtf8(QJsonDocument(sound).toJson(QJsonDocument::Compact)));
    } else {
        ids = clipIds(s, op);
    }
    const Clip& first = *TimelineOps::findClip(s.project.timeline(), ids.first());
    Editor::Retime r{first.speed, first.reverse, first.freeze, first.keepPitch};
    if (op.contains("speed")) r.speed = numberOf(op, "speed", Retime::kMinSpeed, Retime::kMaxSpeed);
    if (op.contains("reverse")) r.reverse = op.value("reverse").toBool();
    if (op.contains("freeze")) r.freeze = op.value("freeze").toBool();
    if (op.contains("keep_pitch")) r.keepPitch = op.value("keep_pitch").toBool();
    // A freeze lasts as long as the clip did: of a clip one frame long that is one frame, hardly what was meant
    if (r.freeze && !first.freeze && first.length() == 1)
        s.notes << QString("freeze keeps the clip's length: clip %1 is one frame long - stretch it with {op:'trim', "
                           "clip:%1, edge:'end', to:<time>}").arg(first.id);
    s.editor.setClipSpeed(ids, r, op.value("ripple").toBool(true));
    applyInterpolate(s, op, ids, op.contains("speed") ? r.speed : 1.0);
}

void opSpeedRamp(Session& s, const QJsonObject& op)
{
    Editor& ed = s.editor;
    const int id = clipOf(s, op).id;
    if (!ed.canRetime(id)) fail("BAD_ARGUMENT", "this clip cannot get a speed ramp (title, still or freeze frame)");
    const auto clip = [&] { return *TimelineOps::findClip(s.project.timeline(), id); };
    const auto fileLength = [&](const Clip& c) {
        const MediaInfo* m = s.project.mediaInfo(c.mediaPath);
        return m ? m->length : 0;
    };
    struct Point {
        int at;
        double speed;
        int smooth;
        double file = -1; // a timeline time: the file position it shows now (resolved again after the old points go)
    };
    // Timeline times mean the clip as it is now (as `info` shows it): read before the old points go, which changes
    // the clip's timing (03-#4: the same `at` gave other points on every call); {clip, source} refs after that
    const Clip now = clip();
    const RetimeMap nowMap(now, fileLength(now));
    QVector<Point> points;
    bool fromStart = false;
    double startSpeed = 0;
    if (!op.value("clear").toBool()) {
        const QJsonArray arr = op.value("points").toArray();
        for (int i = 0; i < arr.size(); ++i) {
            const QString where = QString("points[%1]").arg(i);
            if (!arr[i].isObject()) fail("BAD_ARGUMENT", where + ": must be an object {at, speed, smooth?}");
            const QJsonObject p = arr[i].toObject();
            checkObjectKeys(p, kSpeedRampPointKeys, where);
            if (!p.contains("at")) fail("BAD_ARGUMENT", QString("%1: missing 'at'").arg(where));
            Point pt{0, numberOf(p, "speed", Retime::kMinSpeed, Retime::kMaxSpeed),
                     p.contains("smooth") ? timeValue(s, p.value("smooth"), where + ".smooth") : 0};
            if (!p.value("at").isObject()) {
                const int at = timeValue(s, p.value("at"), where + ".at");
                // A point at the clip's first frame is the speed from the start on (03-#3: refused as "not inside")
                if (at == now.start) {
                    fromStart = true;
                    startSpeed = pt.speed;
                    continue;
                }
                if (at < now.start || at >= now.end())
                    fail("BAD_ARGUMENT", QString("speed point %1 is not inside the clip (%2..%3; a point at %2 sets the "
                                                 "speed from the start)")
                                             .arg(at).arg(now.start).arg(now.end() - 1));
                pt.at = at;
                if (!now.ramp.isEmpty()) pt.file = nowMap.fileFrameAt(now.in + (at - now.start));
            } else {
                pt.at = INT_MIN; // resolved below
            }
            points << pt;
        }
    }
    // Start over: remove the old points (last first)
    for (int i = clip().ramp.size() - 1; i >= 0; --i) ed.removeSpeedPoint(id, i);
    if (op.value("clear").toBool()) return;
    if (points.isEmpty() && !fromStart) fail("BAD_ARGUMENT", "missing 'points' ([{at, speed, smooth?}, …]) or clear:true");
    if (fromStart && op.contains("speed"))
        fail("BAD_ARGUMENT", "a point at the clip's start and 'speed' both set the speed from the start: give one");
    {
        const Clip c = clip();
        const RetimeMap map(c, fileLength(c));
        int i = 0;
        const QJsonArray arr = op.value("points").toArray();
        for (int idx = 0; idx < arr.size(); ++idx) {
            const QJsonObject p = arr[idx].toObject();
            const QString where = QString("points[%1].at").arg(idx);
            if (!p.value("at").isObject()) {
                if (timeValue(s, p.value("at"), where) != now.start) ++i;
                continue;
            }
            points[i++].at = timeValue(s, p.value("at"), where);
        }
        for (Point& p : points)
            if (p.file >= 0) p.at = c.start + int(std::lround(map.materialAtFile(p.file))) - c.in;
    }
    std::sort(points.begin(), points.end(), [](const Point& a, const Point& b) { return a.at < b.at; });
    // Points first (they keep the timing), then the speeds from the last segment on
    const Clip c = clip();
    for (const Point& p : points) {
        if (p.at <= c.start || p.at >= c.end())
            fail("BAD_ARGUMENT", QString("speed point %1 is not inside the clip (%2..%3)").arg(p.at).arg(c.start).arg(c.end() - 1));
        ed.addSpeedPoint(id, p.at);
    }
    if (clip().ramp.size() != points.size()) fail("FAILED", "speed points must be at least one frame apart");
    if (op.contains("speed")) ed.setSegmentSpeed(id, 0, numberOf(op, "speed", Retime::kMinSpeed, Retime::kMaxSpeed));
    if (fromStart) ed.setSegmentSpeed(id, 0, startSpeed);
    for (int i = points.size() - 1; i >= 0; --i) {
        ed.setSegmentSpeed(id, i + 1, points[i].speed);
        if (points[i].smooth > 0) ed.setSpeedPointSmooth(id, i, points[i].smooth);
    }
    double slowest = clip().speed;
    for (const SpeedPoint& p : clip().ramp) slowest = std::min(slowest, p.speed);
    applyInterpolate(s, op, {id}, slowest);
}

// ---------- markers ----------

void opMarker(Session& s, const QJsonObject& op)
{
    const int at = timeOf(s, op, "at");
    const bool has = s.project.timeline().markers.contains(at);
    if (op.contains("name") && !op.value("remove").toBool()) { // a named marker = a chapter of the export
        if (!op.value("name").isString()) fail("BAD_ARGUMENT", "name must be a text (\"\" = no name)");
        s.editor.setMarkerName(at, op.value("name").toString());
        return;
    }
    if (op.value("remove").toBool() ? has : !has) s.editor.toggleMarker(at);
}

void opMarks(Session& s, const QJsonObject& op)
{
    if (op.value("clear").toBool()) return s.editor.clearMarks();
    if (op.contains("in")) s.editor.setMarkIn(timeOf(s, op, "in"));
    if (op.contains("out")) s.editor.setMarkOut(timeOf(s, op, "out") - 1);
}

// ---------- Media Pool ----------

int binOf(Session& s, const QString& path)
{
    // "Name" or "Parent/Child"; created if missing; "Master" alone = the root bin
    int bin = 0;
    if (s.project.isRootBinPath(path)) return bin;
    for (const QString& part : path.split('/', Qt::SkipEmptyParts)) {
        int found = -1;
        for (int child : s.project.childBins(bin))
            if (s.project.binName(child).compare(part, Qt::CaseInsensitive) == 0) found = child;
        bin = found >= 0 ? found : s.project.addBin(bin, part.trimmed());
    }
    return bin;
}

// An existing bin by path, -1 = none; "Master" alone = the root bin (0)
int findBin(const Session& s, const QString& path)
{
    int bin = 0;
    if (s.project.isRootBinPath(path)) return bin;
    for (const QString& part : path.split('/', Qt::SkipEmptyParts)) {
        int found = -1;
        for (int child : s.project.childBins(bin))
            if (s.project.binName(child).compare(part.trimmed(), Qt::CaseInsensitive) == 0) found = child;
        if (found < 0) return -1;
        bin = found;
    }
    return bin;
}

void opBin(Session& s, const QJsonObject& op)
{
    const QString path = op.value("bin").toString();
    if (path.split('/', Qt::SkipEmptyParts).isEmpty()) fail("BAD_ARGUMENT", "bin: the bin's name or path (\"A/B\")");
    const bool change = op.contains("rename") || op.contains("remove") || op.contains("into");
    if (!change) {
        binOf(s, path); // create (with missing parents)
        return;
    }
    const int bin = findBin(s, path);
    if (bin == 0) fail("BAD_ARGUMENT", "the root bin (Master) cannot be renamed, removed or moved");
    if (bin < 0) fail("NOT_FOUND", "no bin " + path + " (`info` lists the bins of the media)");
    if (op.value("remove").toBool()) {
        const int parent = s.project.bin(bin)->parent;
        // its media and sub-bins move up into the parent, a smart bin limited to it too
        if (const QStringList widened = s.project.removeBin(bin); !widened.isEmpty())
            s.notes << QString("smart bins that looked only in %1 now look in %2: %3")
                           .arg(path, parent == 0 ? QStringLiteral("the whole project") : binPath(s.project, parent),
                                widened.join(", "));
        return;
    }
    if (op.contains("into")) {
        const QString into = op.value("into").toString();
        const int target = into.split('/', Qt::SkipEmptyParts).isEmpty() ? 0 : binOf(s, into);
        for (int b = target; b != 0;) { // not into itself or below it
            if (b == bin) fail("BAD_ARGUMENT", "a bin cannot move into itself or one of its sub-bins");
            const auto it = std::find_if(s.project.bins().begin(), s.project.bins().end(),
                                         [b](const MediaBin& x) { return x.id == b; });
            b = it == s.project.bins().end() ? 0 : it->parent;
        }
        s.project.moveBin(bin, target);
    }
    if (op.contains("rename")) {
        const QString name = op.value("rename").toString().trimmed();
        if (name.isEmpty() || name.contains('/')) fail("BAD_ARGUMENT", "rename: a name without '/'");
        s.project.renameBin(bin, name);
    }
}

// Smart bins (core/SmartBins.h): saved searches of the Media Pool, by name (not case-sensitive)
void opSmartBin(Session& s, const QJsonObject& op)
{
    const QString name = op.value("name").toString().trimmed();
    if (name.isEmpty()) fail("BAD_ARGUMENT", "name: the smart bin's name");
    const SmartBin* found = nullptr;
    for (const SmartBin& b : s.project.smartBins())
        if (b.name.compare(name, Qt::CaseInsensitive) == 0) found = &b;
    // A built-in one's name (German, the UI language or English): those cannot be changed, nor a second one made
    // (SmartBins::nameClash, the same check as the Media Pool's)
    using SmartBins::NameClash;
    if (!found && SmartBins::nameClash(name, {}) == NameClash::BuiltIn)
        fail("BAD_ARGUMENT", QString("'%1' is a built-in smart bin: it cannot be changed, renamed or removed (edit a "
                                     "copy under another name)").arg(name));
    if (op.contains("rename")) {
        const QString to = op.value("rename").toString().trimmed();
        switch (SmartBins::nameClash(to, s.project.smartBins(), found ? found->id : 0)) {
        case NameClash::BuiltIn: fail("BAD_ARGUMENT", QString("'%1' is the name of a built-in smart bin").arg(to));
        case NameClash::Taken: fail("BAD_ARGUMENT", QString("there is a smart bin '%1' already").arg(to));
        case NameClash::None: break;
        }
    }
    if (op.value("remove").toBool()) {
        if (!found) fail("NOT_FOUND", "no smart bin " + name + " (`info` lists them)");
        s.project.removeSmartBin(found->id);
        return;
    }
    SmartRules rules = found ? found->rules : SmartRules{};
    if (op.contains("rules")) {
        if (!op.value("rules").isObject()) fail("BAD_ARGUMENT", "rules: must be an object, e.g. {used:false, kind:['video']}");
        QJsonObject given = op.value("rules").toObject();
        checkObjectKeys(given, SmartBins::keys(), "rules");
        if (given.value("fps").isObject()) checkObjectKeys(given.value("fps").toObject(), kMinMaxKeys, "rules.fps");
        if (given.value("duration").isObject()) checkObjectKeys(given.value("duration").toObject(), kMinMaxKeys, "rules.duration");
        if (given.contains("date")) {
            if (!given.value("date").isObject()) fail("BAD_ARGUMENT", "rules.date: must be an object {from, to} as YYYY-MM-DD");
            checkObjectKeys(given.value("date").toObject(), kDateRangeKeys, "rules.date");
        }
        // bin: a path like op bin's ("Clips/B-Roll"; the bin and its sub-bins), or an id; "Master" = the whole project
        if (const QJsonValue b = given.value("bin"); b.isString()) {
            const int bin = findBin(s, b.toString());
            if (bin < 0) fail("NOT_FOUND", "rules.bin: no bin " + b.toString() + " (`info` lists the bins of the media)");
            given["bin"] = bin;
        } else if (b.isDouble() && b.toDouble() > 0 && !s.project.bin(b.toInt())) {
            fail("NOT_FOUND", QString("rules.bin: no bin with id %1").arg(b.toInt()));
        }
        QString error;
        if (!SmartBins::fromJson(given, &rules, true, &error)) fail("BAD_ARGUMENT", "rules: " + error);
    } else if (!found && !op.contains("rename")) {
        fail("BAD_ARGUMENT", "a new smart bin needs rules (e.g. {used:false})");
    }
    const QString rename = op.value("rename").toString().trimmed();
    if (op.contains("rename") && rename.isEmpty()) fail("BAD_ARGUMENT", "rename: the new name");
    if (!found) {
        if (op.contains("rename")) fail("NOT_FOUND", "no smart bin " + name + " to rename");
        s.project.addSmartBin(name, rules);
        return;
    }
    s.project.setSmartBin(found->id, rename.isEmpty() ? found->name : rename, rules);
}

void opMedia(Session& s, const QJsonObject& op)
{
    QStringList paths;
    const QJsonValue v = op.value("media");
    for (const QJsonValue& x : v.isArray() ? v.toArray() : QJsonArray{v}) paths << s.media(x.toString()).path;
    if (op.contains("bin")) s.project.moveMediaToBin(paths, binOf(s, op.value("bin").toString()));
    if (op.contains("color")) {
        const QString c = op.value("color").toString();
        if (!c.isEmpty() && !trackColorInfo(c)) fail("BAD_ARGUMENT", "color: same names as track colors (orange, blue, …) or \"\"");
        s.project.setClipColor(paths, c);
    }
    if (op.contains("flags")) {
        s.project.clearFlags(paths);
        for (const QJsonValue& f : op.value("flags").toArray()) {
            if (!flagColorInfo(f.toString())) fail("BAD_ARGUMENT", "flags: blue, cyan, green, yellow, red, pink, purple, … got " + f.toString());
            s.project.setFlag(paths, f.toString(), true);
        }
    }
    if (op.contains("picture_aspect")) s.project.setMediaPictureAspect(paths, pictureAspectOf(op.value("picture_aspect")));
    if (op.contains("in") || op.contains("out")) {
        for (const QString& p : paths) {
            if (op.contains("in")) s.editor.setSourceMarkIn(p, spanOf(s, op, "in"));
            if (op.contains("out")) s.editor.setSourceMarkOut(p, spanOf(s, op, "out") - 1);
        }
    }
}

// Out of the Media Pool (the files stay on disk); media a timeline uses only with with_clips (their clips go too)
void opRemoveMedia(Session& s, const QJsonObject& op)
{
    if (!op.contains("media")) fail("BAD_ARGUMENT", "missing 'media' (a file or a list of files in the Media Pool)");
    QStringList paths;
    const QJsonValue v = op.value("media");
    for (const QJsonValue& x : v.isArray() ? v.toArray() : QJsonArray{v}) {
        const QString path = absolute(x.toString());
        if (!s.project.mediaInfo(path)) fail("NOT_FOUND", "not in the Media Pool: " + path + " (`info` lists the media)");
        paths << path;
    }
    if (paths.isEmpty()) fail("BAD_ARGUMENT", "media: an empty list");
    const QVector<QPair<int, int>> usage = s.project.mediaUsage(paths);
    const bool withClips = op.value("with_clips").toBool();
    if (!usage.isEmpty() && !withClips) {
        QStringList where;
        int clips = 0;
        for (const auto& [sequence, n] : usage) {
            where << QString("'%1' (id %2): %3").arg(s.project.sequenceName(sequence)).arg(sequence).arg(n);
            clips += n;
        }
        fail("IN_USE", QString("%1 clip(s) use this media (%2); with_clips:true removes those clips too")
                           .arg(clips).arg(where.join(", ")));
    }
    // The answer lists clips only: say what left the pool (the file stays on disk)
    QStringList names;
    for (const QString& path : paths) names << QFileInfo(path).fileName();
    QString note = QString("remove_media: %1 out of the Media Pool (not deleted from disk)").arg(names.join(", "));
    if (withClips && !usage.isEmpty()) {
        int clips = 0;
        for (const auto& u : usage) clips += u.second;
        note += QString("; %1 clip(s) in %2 timeline(s) removed with the media").arg(clips).arg(usage.size());
    }
    s.notes << note;
    s.project.removeMedia(paths, withClips);
}

// ---------- copy, insert ----------

void opCopy(Session& s, const QJsonObject& op)
{
    // group:true: the clips' groups too, the copies form a group of their own
    const QVector<int> ids = withGroups(s, op, clipIds(s, op), "copy");
    const int at = timeOf(s, op, "at");
    qint64 first = kMaxFrame, last = 0;
    for (int id : ids)
        if (const Clip* c = TimelineOps::findClip(s.project.timeline(), id)) {
            first = std::min<qint64>(first, c->start);
            last = std::max<qint64>(last, c->end());
        }
    checkFrameLimit(at + std::max<qint64>(0, last - first), "copy: the last clip");
    s.selection.set(QSet<int>(ids.begin(), ids.end()));
    s.editor.copySelection();
    s.selection.clear();
    s.editor.paste(at);
}

// Source edits like F9–F12 in the app; `at` (and for fit_to_fill `to`) instead of playhead and timeline In/Out
void opSourceEdit(Session& s, const QJsonObject& op, Editor::SourceEditMode mode)
{
    const MediaInfo m = s.media(op.value("media").toString());
    // Source In/Out of the clip for this edit only (the app's marks stay as they were)
    const int in = spanOf(s, op, "in", 0);
    const int requestedOut = op.contains("out") ? spanOf(s, op, "out") : m.length;
    const int out = std::min(requestedOut, m.length);
    if (in >= out) fail("BAD_ARGUMENT", "empty source range");
    // Replace keeps the length of the clip there, `out` shortens nothing
    if (mode != Editor::SourceEditMode::Replace)
        noteShortenedSource(s, op.value("op").toString(), m, in, requestedOut, out);
    const int track = parseTrack(op.value("track"));
    const int at = timeOf(s, op, "at");
    const bool fit = mode == Editor::SourceEditMode::FitToFill;
    const int to = fit ? timeOf(s, op, "to") : 0;
    if (fit && to <= at) fail("BAD_ARGUMENT", "'to' must be after 'at'");
    const int markIn = s.project.timeline().markIn, markOut = s.project.timeline().markOut;
    if (markIn >= 0 || markOut >= 0) s.editor.clearMarks();
    if (fit) {
        s.editor.setMarkIn(at);
        s.editor.setMarkOut(to - 1);
    }
    s.project.setMediaMarks(m.path, in, out - 1);
    s.editor.setTargetTracks(track, track);
    const int end = s.editor.sourceEdit(mode, m.path, in, at);
    s.project.setMediaMarks(m.path, m.markIn, m.markOut);
    s.editor.clearMarks();
    if (markIn >= 0) s.editor.setMarkIn(markIn);
    if (markOut >= 0) s.editor.setMarkOut(markOut);
    if (end < 0) fail("FAILED", "could not edit there (replace/ripple_overwrite need a clip under `at` on the track)");
}

} // namespace

void captionsOp(Session& s, const QJsonObject& op) { opCaptions(s, op); }

// interpolate: what fills the time between two source frames where the clip plays slower than its source. Without
// it a strong slowdown gets a hint (the clip keeps repeating frames: the user's choice, never switched on silently)
void applyInterpolate(Session& s, const QJsonObject& op, const QVector<int>& ids, double slowest)
{
    if (op.contains("interpolate")) {
        FrameInterp mode = FrameInterp::Repeat;
        if (!frameInterpFromId(op.value("interpolate").toString(), &mode))
            fail("BAD_ARGUMENT", "interpolate is 'repeat' (repeat frames), 'blend' (cross-fade the neighbouring frames) "
                                 "or 'flow' (compute the motion: smooth slow motion)");
        s.editor.setFrameInterpolation(ids, mode);
        return;
    }
    const Clip* c = ids.isEmpty() ? nullptr : TimelineOps::findClip(s.project.timeline(), ids.first());
    if (c && slowest < 0.6 && c->interpolate == FrameInterp::Repeat && !c->freeze)
        s.notes << QString("slowed to %1 %: each source frame is shown repeatedly (can stutter); interpolate:'flow' "
                           "computes in-between pictures (smooth slow motion, e.g. game clips), 'blend' cross-fades them")
                       .arg(std::lround(slowest * 100));
}

QJsonObject transitionStyleJson(const TransitionStyle& st)
{
    const TransitionStyle def;
    QJsonObject o;
    if (st.type != def.type) o["type"] = transitionTypeInfo(st.type).id;
    if (st.align != def.align) o["align"] = QStringList{"center", "start", "end"}.value(int(st.align));
    if (st.type == TransitionType::DipToColor) o["color"] = st.color.name();
    if (st.softness != def.softness) o["softness"] = st.softness;
    if (st.border != def.border) o["border"] = st.border;
    if (st.isLuma()) {
        o["luma"] = EffectFolders::isBuiltin(st.luma) ? EffectFolders::builtinId(st.luma) : st.luma;
        if (st.invert) o["invert"] = true;
    }
    if (st.audio != def.audio) o["audio_curve"] = audioCurveInfo(st.audio).id;
    if (st.ease != def.ease) o["ease"] = motionEaseInfo(st.ease).id;
    if (st.hasBlur()) o["blur"] = st.blur;
    return o;
}

void addEditOps(QVector<OpDef>& ops)
{
    ops << OpDef{"title", "{op:'title', text?, kind?, at?, duration?, track?, clip?, <style>, fill?, gradient?, texture?, edge3d?, shadow?, glow?, text3d?, enter?, exit?, type_speed?, cursor?, scroll?}",
                 "new title (duration default 5s; on `track` it overwrites only [at, at+duration) like `place`, also an "
                 "earlier title there; without track it goes on the video track "
                 "above the clips in that range, so overlapping titles all show) or with clip: change one (a new duration "
                 "keeps its start; longer overwrites only the added range)",
                 "Style (pixels of the timeline format, from the center, y up; default: Sans, size 80, white, centered): " + kStyleFields
                     + ". Colors \"#rrggbb\" or \"#aarrggbb\". text may have several lines (\\n). " + kLookFields + ". "
                     + kAnimFields + ". " + kScrollFields + ". Placing over an earlier title: the notes say what was cut or removed. "
                     + kGeneratorFields
                     + ". Example counter: {op:'title', kind:'counter', from:0, to:1000, suffix:' kills', at:'2s', "
                       "duration:'3s', size:160}. Example credits: {op:'title', text:'Credits\\n\\nDirector\\tAnna\\nCamera\\tBen', "
                       "scroll:'roll', at:'1:20', duration:'20s', size:50}.",
                 opTitle, kStyleKeys + kGeneratorKeys + TitleLookJson::keys() + QStringList{"type_speed", "cursor"},
                 {{"gradient", kGradientKeys},
                  {"gradient.stops[]", kGradientStopKeys},
                  {"texture", kTextureKeys},
                  {"edge3d", kEdge3dKeys},
                  {"shadow", kShadowKeys},
                  {"glow", kGlowKeys},
                  {"text3d", kText3dKeys},
                  {"enter", kAnimKeys},
                  {"exit", kAnimKeys},
                  {"scroll", kScrollKeys}}}
        << OpDef{"adjustment", "{op:'adjustment', at?, duration?, track?}",
                 "adjustment clip (adjustment layer): no picture of its own; its effects, colour, transform, opacity "
                 "and fades work on everything on the video tracks below it during its range",
                 "at (default 0), duration (default 5s). Without track it never overwrites: it goes on a free video track "
                 "above every picture clip in that range, below the titles where one is free there (else above them; "
                 "the notes say so); on `track` it overwrites [at, at+duration) like a title, also titles. "
                 "Tracks above it stay untouched. Effect clip_shape (or a key) on it: it works only inside, elsewhere the picture "
                 "below shows as it is. The notes give its id as {adjustment: id}; then give it a look with "
                 "the clip ops: color (grade the whole edit), effect (blur, glitch, ffmpeg_filter, shader …), "
                 "transform / keyframe (zoom, position, rotation: a zoom punch over everything), accent with "
                 "clips:[id] (punch / flash on beats), fade (in/out), keyframe param opacity (opacity 50 = half the "
                 "effect). What its transform leaves free or an effect cuts out (key, clip shape) is black; an echo (comp) has no "
                 "copies on it. A transition on it (or between two of them: a dissolve "
                 "from one look to the next) fades its strength; wipes, luma wipes and dips work as that plain fade. Trim, move, split and delete it like any clip; "
                 "`info` lists it with kind 'adjustment'. Example: {op:'adjustment', at:'0s', duration:'1:30'} then "
                 "{op:'color', clips:[<id>], saturation:65, contrast:1.1}.",
                 opAdjustment}
        << OpDef{"trim", "{op:'trim', clip, edge?:'start'|'end', by|to, mode?, overwrite?}",
                 "move a clip edge; mode normal (default, no ripple), ripple, roll (the cut), slip (content, by only), "
                 "slide (clip between its neighbours)",
                 "by/to in frames (or times). normal stops at a neighbouring clip; overwrite:true runs over it instead "
                 "(the neighbour is shortened or removed where the clip now lies, like dragging an edge in the app). slip shows other source frames in the same place: by > 0 = later "
                 "material; the clip's keyframes stay where they are in the clip (an animation keeps its timing, "
                 "they never leave the clip). Only the place of Color page windows (x, y, size, rotation) moves with the "
                 "content, so a window tracked to a face stays on it. A single-element clips:[id] is also accepted as "
                 "clip:id (with a note).",
                 opTrim, {"clips"}} // clipOf: a list of one
        << OpDef{"transition", "{op:'transition', at|clips, type?, length?, align?, kind?, trim?, remove?, …}",
                 "transition at the cut nearest to `at` (all tracks) or at both edges of the clips (default cross "
                 "dissolve, 1s)",
                 "type: cross_dissolve, dip_color (color), wipe_right, wipe_left, wipe_down, wipe_up (softness 0..100, "
                 "border px, border_color), luma (luma: built-in name from `effects` or an image file, softness, "
                 "invert), push_right/left/down/up (the new shot pushes the old one out in that direction), "
                 "whip_right/left/down/up (a fast push with motion blur, blur 0..100, default 50; eased in_out). "
                 "Hits for cuts on a beat, the picture changes exactly on the cut and they need no spare material: "
                 "impact (both pictures as a hard black and white negative, then the new one inverted, then normal; default 4 frames), "
                 "zoom_in/zoom_out (rushes towards/away from the viewer through the cut), spin_right/spin_left (turns "
                 "through the cut) - both 1/3 s, blur 0..100, eased in_out -, glitch (torn strips, split colours; 1/4 s). "
                 "ease (wipes, pushes, whips, zooms, spins, luma): linear (default), in, out, in_out. align: center, start, end (relative to the cut). audio_curve: plus3, zero, minus3. "
                 "kind: only 'video' or 'audio' tracks. Alone at a clip edge it fades from/to black (silence). "
                 "remove:true removes them; existing ones change their style/length. A cut without spare material "
                 "(clips used to their ends) gets none; trim:true ripple-trims the clips there so it fits.",
                 opTransition,
                 kClipKeys + QStringList{"color", "softness", "border", "border_color", "invert", "audio_curve", "luma",
                                         "ease", "blur"}}
        << OpDef{"track", "{op:'track', track, name?, lock?, mute?, hidden?, color?, move_to?}",
                 "track header settings; subtitle tracks (ST1 …) take name, enabled, lock, the title style and the "
                 "word caption style",
                 "Video/audio track colors: orange, apricot, yellow, lime, olive, green, teal, navy, blue, purple, "
                 "violet, pink, tan, beige, brown, chocolate. Subtitle style: " + kStyleFields
                     + " (y = distance from the bottom edge). Word captions: captions (lines|karaoke|word), "
                     + kCaptionFields + ".",
                 opTrack, QStringList{"enabled", "captions"} + kStyleKeys + kCaptionKeys}
        << OpDef{"add_subtitle_track", "{op:'add_subtitle_track', name?, copy_from?}",
                 "add a subtitle track (empty, or copied from copy_from)",
                 "copy_from: subtitle track to copy (e.g. 'ST1' or 1); copies cues (with fresh ids), style and word "
                 "caption settings into the new track (useful for translating: copy the track, then update cue texts "
                 "with 'subtitle').",
                 opAddSubtitleTrack}
        << OpDef{"captions",
                 "{op:'captions', style?:'karaoke'|'word'|'beat'|'lines', words?:[{from, to, text, speaker?, stress?}], "
                 "stress?:[words], speakers?:[names], track?:'A1', from?, to?, max_words?, beats?:[times], bpm?, "
                 "first_beat?, name?}",
                 "word-by-word captions (shorts/reels style) from the transcript as a new, visible subtitle track",
                 "style: karaoke = the phrase stays, the spoken word lights up (highlight colour, slightly bigger); "
                 "word = one word at a time that pops in; beat = word by word, each word on the next beat (beats: "
                 "the times from `beats` with beats:true, or bpm + first_beat for a regular grid); lines = plain "
                 "subtitles with word times. stress:[words] (or words[].stress:true) emphasizes individual words in "
                 "accent colour and larger size. Words: the media transcripts (Transcript panel; they follow trims and "
                 "speed changes, track = only that audio track's clips) or words = the 'words' list of `transcribe` "
                 "on the project with words:true (timeline frames; speaker: a number per voice - several speakers get a "
                 "visible track each, named by speakers[n], all at their own times: one talking over another is shown "
                 "above, each in its own colour) - `transcribe` with apply:true and captions:'<style>' "
                 "does both in one call. max_words = words per caption (default 4, word/beat 3). Text style keys as for "
                 "'track' (" + kStyleFields + "; y = bottom of the text above the picture's bottom) and " + kCaptionFields
                     + ". The default style is big bold text with an outline, on 9:16 above the part phone apps cover. "
                       "Word styles are burned into the picture; an embedded subtitle stream (render "
                       "embed_subtitles:true) or an SRT/VTT file carries the plain text. Change it later with "
                       "{op:'track', track:'ST2', captions:'word', highlight:'#ff0'}.",
                 opCaptions, kStyleKeys + kCaptionKeys, {{"words[]", kCaptionWordKeys}}}
        << OpDef{"link", "{op:'link'|'unlink', clips}", "link clips (move/cut together) or unlink them", {},
                 [](Session& s, const QJsonObject& op) { opLink(s, op, true); }}
        << OpDef{"unlink", {}, {}, {}, [](Session& s, const QJsonObject& op) { opLink(s, op, false); }}
        << OpDef{"group", "{op:'group', clips, name?}",
                 "group clips of any tracks (a click in the app selects the group; ops take it along with group:true)",
                 "The named clips (with their linked partners unless linked:false; at least two, no subtitles) become "
                 "one new group; a clip in another group leaves it (a group whose clips on unlocked tracks are all "
                 "named grows instead and keeps its name). name: optional, at most 60 characters, `info` shows it; "
                 "clips on locked tracks are left out (a note names them). A cut's right group gets the name with "
                 "the next free number (\"Intro 2\"). Ripples and the magnetic V1 (delete with ripple, insert, speed "
                 "with ripple, a V1 gap closing) take the rest of a group along when they move part of it; when "
                 "that cannot be done (onto another clip, before 0, a locked track) the group stays and a note says "
                 "so. In `info` each "
                 "clip of a group has `group` (its id) and the timeline lists `groups` [{id, clips, name}]. Ops "
                 "move, delete, enable/disable and copy act on the named clips (and their links) unless group:true: "
                 "then the named clips' whole groups go along with all their linked partners (a note says which "
                 "clips; clips on locked tracks stay); trim, fade, speed, effects act on the named clips only. A "
                 "split through a group's clips (split without clip, or with clip and group:true) cuts the group in "
                 "two: the pieces before the cut stay one group, those after become another; split with clip alone "
                 "cuts only that clip and its partners. Edits that cut to make room (insert) keep a group whole. "
                 "Copies get a group of their own.",
                 opGroup, kClipKeys}
        << OpDef{"ungroup", "{op:'ungroup', clips|group}",
                 "dissolve the groups of the named clips (or group ids from `info`)",
                 "clips or group, not both. Clips in no group: nothing changes (ok, a note says so); a group id the "
                 "timeline does not have fails NOT_FOUND.",
                 opUngroup,
                 QStringList{"clip"}} // the named clips' own groups: no `linked` (it would change nothing)
        << OpDef{"speed", "{op:'speed', clips, speed?, reverse?, freeze?, keep_pitch?, interpolate?, ripple?:true}",
                 "clip speed (1 = normal, 0.01..100), reverse, freeze frame; ripple: length follows, later clips move",
                 "interpolate = what fills the time between two source frames when slower than the source: 'repeat' "
                 "(each frame shown again, default), 'blend' (cross-fade of the two neighbouring frames, cheap) or "
                 "'flow' (computes the motion: smooth slow motion; a static HUD stays sharp, no in-between across a "
                 "cut). Use 'flow' for slow motion of game clips and sports. freeze:true stops the named pictures "
                 "only, their linked sound plays on (linked:true: silent too); the clip keeps its length, `trim` makes a "
                 "still longer or shorter.",
                 opSpeed, kClipKeys}
        << OpDef{"speed_ramp", "{op:'speed_ramp', clip, points:[{at, speed, smooth?}], speed?, interpolate?} or {…, clear:true}",
                 "speed ramp: from each point on its own speed (speed = before the first point)",
                 "at = timeline frame inside the clip as it is now (as `info` shows it, earlier points included), or "
                 "{clip, source:\"12.4s\"} = where the clip plays that source time (safest); a point at the clip's "
                 "first frame = the speed from the start (like speed). speed replaces the clip's own speed before the "
                 "first point; without it that stays. smooth = frames of a soft change around the "
                 "point. The clip length follows the speeds, later clips move. Replaces earlier points. interpolate as "
                 "for speed ('flow' = smooth slow parts). A single-element clips:[id] is also accepted as clip:id (with a note).",
                 opSpeedRamp, {"clips"}, {{"points[]", kSpeedRampPointKeys}}} // clipOf: a list of one
        << OpDef{"marker", "{op:'marker', at, name?, remove?}",
                 "at may be {media, source} to mark a moment of the material",
                 "name: the marker's name (also on a marker already there; \"\" = none) - named markers become "
                 "chapters of a render (render chapters)", opMarker}
        << OpDef{"marks", "{op:'marks', in?, out?, clear?}", "timeline In/Out range (I/O)", {}, opMarks}
        << OpDef{"media", "{op:'media', media, bin?, color?, flags?, in?, out?, picture_aspect?}",
                 "Media Pool: move into a bin (\"Name\" or \"A/B\", created if missing), clip color, flags, source "
                 "In/Out, picture shape of its new clips",
                 "picture_aspect: '4:3' = clips placed from these videos from now on show the picture at 4:3 (a "
                 "recording of a 4:3 game stretched to 16:9; clips already in a timeline: op picture_aspect), 'file' "
                 "= the file's own shape again.",
                 opMedia}
        << OpDef{"remove_media", "{op:'remove_media', media, with_clips?:false}",
                 "Media Pool: take files out (not from disk); media a timeline uses only with with_clips:true (their "
                 "clips leave every timeline too)",
                 "media = a file or a list of files in the Media Pool. Without with_clips the op fails with IN_USE if "
                 "any timeline (compound and multicam clips included) uses one of them and says how many clips where. "
                 "with_clips:true removes those clips too (a gap stays, nothing moves up); a clip that only reads the file in "
                 "its compositing graph or as a title texture stays, that reference is cleared. A file of a watch folder is "
                 "not taken again by its watch. In the app it is one undo step that brings everything back.",
                 opRemoveMedia}
        << OpDef{"bin", "{op:'bin', bin, rename?, into?, remove?}",
                 "Media Pool bins: create (with missing parents), rename, move into another bin (\"\" = top level) or "
                 "remove",
                 "bin = \"Name\" or \"A/B\" (not case-sensitive); \"Master\" alone is the top level (also for "
                 "into and op media's bin). Without rename/into/remove the bin is created. "
                 "remove:true deletes the bin; its media and sub-bins move into its parent bin (nothing is deleted "
                 "from disk). `info` media show their bin as a path.",
                 opBin}
        << OpDef{"smart_bin", "{op:'smart_bin', name, rules?, rename?, remove?}",
                 "Media Pool smart bin (a saved search below the bins: shows whatever matches now): create or change "
                 "its rules, rename, remove",
                 "rules (all must match; match:'any' = one is enough): words (search words: name, kind, colour, "
                 "flags, format like \"4K\"), kind [video|audio|image|timeline] (any of), flag [ids], color [ids or "
                 "'none'] (any of), used (true = in a timeline, false = unused), shape landscape|portrait|square, "
                 "min_size (the picture's shorter side, 1080 = Full HD), fps {min, max}, duration {min, max} "
                 "(seconds), transcript (true = has speech transcribed), date {from, to} (file date, YYYY-MM-DD); "
                 "bin (a bin's path like op bin's, \"Clips/B-Roll\": only what lies in it or its sub-bins, whatever match "
                 "says). "
                 "Given rules replace the old ones. Built in (cannot be changed): Unbenutzt/Unused, Hochformat/Vertical, "
                 "Mit Sprache/With speech. `info` lists the project's smart bins with their rules and matching media. "
                 "Example: {op:'smart_bin', name:'Vertical 60', rules:{kind:['video'], shape:'portrait', fps:{min:50}}}.",
                 opSmartBin, {},
                 {{"rules", SmartBins::keys()},
                  {"rules.fps", kMinMaxKeys},
                  {"rules.duration", kMinMaxKeys},
                  {"rules.date", kDateRangeKeys}}}
        << OpDef{"copy", "{op:'copy', clips, at, group?}", "copy clips to `at` (same tracks, overwrites)", {}, opCopy,
                 kClipKeys}
        << OpDef{"insert", "{op:'insert'|'replace'|'place_on_top'|'ripple_overwrite', media, at, in?, out?, track?}",
                 "source edits like F9–F12: insert (later clips move right), replace (the clip under `at`, keeps its "
                 "length), place_on_top (first free track above), ripple_overwrite (replace, the rest moves by the "
                 "length difference)",
                 {}, [](Session& s, const QJsonObject& op) { opSourceEdit(s, op, Editor::SourceEditMode::Insert); }}
        << OpDef{"replace", {}, {}, {},
                 [](Session& s, const QJsonObject& op) { opSourceEdit(s, op, Editor::SourceEditMode::Replace); }}
        << OpDef{"place_on_top", {}, {}, {},
                 [](Session& s, const QJsonObject& op) { opSourceEdit(s, op, Editor::SourceEditMode::PlaceOnTop); }}
        << OpDef{"ripple_overwrite", {}, {}, {},
                 [](Session& s, const QJsonObject& op) { opSourceEdit(s, op, Editor::SourceEditMode::RippleOverwrite); }}
        << OpDef{"fit_to_fill", "{op:'fit_to_fill', media, at, to, in?, out?, track?}",
                 "source range sped up/slowed down to fill exactly [at, to) (overwrites)", {},
                 [](Session& s, const QJsonObject& op) { opSourceEdit(s, op, Editor::SourceEditMode::FitToFill); }};
}

} // namespace Cli::detail
