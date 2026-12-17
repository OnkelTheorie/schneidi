// SPDX-License-Identifier: AGPL-3.0-only
// Compositing node kinds of package E (0.19): text, shadow, glitch, outline, light_wrap; aura, sparkle (0.30)
//
// text       - a title drawn like a title clip (core TitleStyle + TitleLook: font, colour, outline, box, fill gradient
//              or texture, 2.5D edge, shadow, glow), placed by the centre of its block (x, y 0..1 of the picture)
// shadow     - a drop shadow from the alpha of `src`, laid under it (offset, soft, colour, opacity)
// glitch     - digital glitch on `src`: RGB split, shifted blocks, jittered lines, noise; a new pattern every frame
//              from `seed` + the frame number (deterministic), strength 0 = the input unchanged
// outline    - an edge drawn from the alpha of `src` (RGBA or mask) via exact Euclidean distance (outside under src,
//              inside over src, center half each; anti-aliased border, optional soft blur)
// light_wrap - light of `bg` wraps softly around the inner edge of the keyed `fg` (screen or normal mix, alpha kept)
// aura       - a glow hugging the outline of `src`: wide halo, bright core at the edge, rising flames (flicker)
// sparkle    - glowing dots and 4-pointed star twinkles born near the outline of `src` (or on it, or anywhere), rising
//              and fading; each particle's state follows from time and seed alone (no state across frames)
#include "engine/picture/CompNodes.h"

#include "core/I18n.h"
#include "core/Types.h"
#include "engine/VideoEffects.h"
#include "engine/picture/TitleLook.h"
#include "engine/video/Blend.h"
#include "engine/video/Compose.h"
#include "engine/video/Distance.h"
#include "engine/video/Text.h"

#include <QFontMetricsF>
#include <QImage>

#include <algorithm>
#include <cmath>

namespace Picture::Comp {

namespace {

// Parameter rows (label = German key, translated here)
EffectParam param(const QString& key, const char* label, EffectParam::Type type, const QVariant& def)
{
    EffectParam p;
    p.key = key;
    p.label = T(label);
    p.type = type;
    p.defaultValue = def;
    return p;
}
EffectParam num(const QString& key, const char* label, double def, double lo, double hi, double step = 1,
                int decimals = 1)
{
    EffectParam p = param(key, label, EffectParam::Double, def);
    p.min = lo;
    p.max = hi;
    p.step = step;
    p.decimals = decimals;
    return p;
}
EffectParam color(const QString& key, const char* label, const QColor& def)
{
    return param(key, label, EffectParam::Color, def.name(QColor::HexArgb));
}
EffectParam flag(const QString& key, const char* label, bool def) { return param(key, label, EffectParam::Bool, def); }
EffectParam choice(const QString& key, const char* label, const QStringList& values, const QStringList& labels)
{
    EffectParam p = param(key, label, EffectParam::Choice, values.value(0));
    p.choices = values;
    p.choiceLabels = labels;
    return p;
}
// A free text: there is no text parameter type; Path keeps a string as it is (files are only the keys listed in
// core/CompGraph.cpp kFileKeys – "text"/"font" are not, "texture" is)
EffectParam text(const QString& key, const char* label, const QString& def)
{
    return param(key, label, EffectParam::Path, def);
}

// ---------- text ----------

QVector<EffectParam> textParams()
{
    const TitleStyle d;
    const TitleLook l;
    QVector<EffectParam> p{
        text("text", N_("Text"), QStringLiteral("Titel")),
        text("font", N_("Schriftart"), d.font),
        num("size", N_("Größe"), d.size, 1, 1000, 0.5, 1),
        color("color", N_("Farbe"), d.color),
        flag("bold", N_("Fett"), d.bold),
        flag("italic", N_("Kursiv"), d.italic),
        choice("align", N_("Ausrichtung"), {"center", "left", "right"},
               {T("Zentriert"), T("Linksbündig"), T("Rechtsbündig")}),
        num("x", N_("Position X"), 0.5, -1, 2, 0.001, 3),
        num("y", N_("Position Y"), 0.5, -1, 2, 0.001, 3),
        flag("outline", N_("Umrandung"), false),
        color("outline_color", N_("Umrandungsfarbe"), d.outlineColor),
        num("outline_width", N_("Breite"), d.outlineWidth, 0, 200, 0.1, 1),
        flag("box", N_("Hintergrund"), false),
        color("box_color", N_("Hintergrundfarbe"), d.boxColor),
        num("box_padding", N_("Abstand"), d.boxPad, 0, 500, 0.5, 1),
        choice("fill", N_("Füllung"), {"solid", "gradient", "texture"}, {T("Einfarbig"), T("Verlauf"), T("Textur")}),
        num("stops", N_("Verlaufsfarben"), 2, 2, 4, 1, 0),
        num("angle", N_("Verlaufswinkel"), l.gradAngle, -360, 360, 1, 0),
    };
    // Gradient stops c0..c3 at a0..a3 (a < 0 = evenly spaced); default the title colour to a darker one
    const QColor stopDefaults[4] = {d.color, d.color.darker(170), QColor(255, 210, 0), QColor(255, 60, 0)};
    for (int i = 0; i < 4; ++i) {
        p << color(QString("c%1").arg(i), N_("Verlaufsfarbe"), stopDefaults[i]);
        p << num(QString("a%1").arg(i), N_("Verlaufsstelle"), -1, -1, 1, 0.01, 2);
    }
    p << text("texture", N_("Textur"), {})
      << num("texture_scale", N_("Texturmaßstab"), l.texScale, 0.01, 100, 0.01, 2)
      << num("texture_x", N_("Textur X"), 0, -100000, 100000) << num("texture_y", N_("Textur Y"), 0, -100000, 100000)
      << flag("edge", N_("Kante"), false) << num("edge_depth", N_("Tiefe"), l.edgeDepth, 0, 500, 0.5, 1)
      << num("edge_angle", N_("Kantenwinkel"), l.edgeAngle, -360, 360, 1, 0)
      << color("edge_color", N_("Kantenfarbe"), l.edgeColor) << flag("edge_light", N_("Licht von oben"), l.edgeLight)
      << flag("shadow", N_("Schatten"), false) << num("shadow_x", N_("Schatten X"), l.shadowX, -1000, 1000, 0.5, 1)
      << num("shadow_y", N_("Schatten Y"), l.shadowY, -1000, 1000, 0.5, 1)
      << num("shadow_soft", N_("Weichheit"), l.shadowSoft, 0, 500, 0.5, 1)
      << color("shadow_color", N_("Schattenfarbe"), l.shadowColor)
      << num("shadow_opacity", N_("Deckkraft"), l.shadowOpacity, 0, 1, 0.01, 2) << flag("glow", N_("Glühen"), false)
      << num("glow_radius", N_("Radius"), l.glowRadius, 0, 500, 0.5, 1)
      << color("glow_color", N_("Glühfarbe"), l.glowColor)
      << num("glow_strength", N_("Stärke"), l.glowStrength, 0, 1, 0.01, 2)
      << num("opacity", N_("Deckkraft"), 1, 0, 1, 0.01, 2);
    p << visibleRangeParams();
    return p;
}

// The node's values as a title style (the same fields a title clip has)
TitleStyle styleOf(NodeCtx& ctx)
{
    TitleStyle s;
    s.text = ctx.text("text");
    s.font = ctx.text("font");
    s.size = std::max(1.0, ctx.num("size"));
    s.color = ctx.color("color");
    s.bold = ctx.num("bold") != 0;
    s.italic = ctx.num("italic") != 0;
    const int align = int(ctx.num("align")); // choice index: center, left, right
    s.align = align == 1 ? 0 : align == 2 ? 2 : 1;
    s.outlineOn = ctx.num("outline") != 0;
    s.outlineColor = ctx.color("outline_color");
    s.outlineWidth = std::max(0.0, ctx.num("outline_width"));
    s.boxOn = ctx.num("box") != 0;
    s.boxColor = ctx.color("box_color");
    s.boxPad = std::max(0.0, ctx.num("box_padding"));
    TitleLook& l = s.look;
    l.fill = TitleFill(std::clamp(int(ctx.num("fill")), 0, 2));
    const int stops = std::clamp(int(std::lround(ctx.num("stops"))), 2, 4);
    for (int i = 0; i < stops; ++i) {
        const double at = ctx.num(QString("a%1").arg(i));
        l.stops << ColorStop{at < 0 ? double(i) / (stops - 1) : std::min(1.0, at), ctx.color(QString("c%1").arg(i))};
    }
    l.gradAngle = ctx.num("angle");
    l.texture = ctx.text("texture");
    l.texScale = std::max(0.01, ctx.num("texture_scale"));
    l.texX = ctx.num("texture_x");
    l.texY = ctx.num("texture_y");
    l.edgeOn = ctx.num("edge") != 0;
    l.edgeDepth = std::max(0.0, ctx.num("edge_depth"));
    l.edgeAngle = ctx.num("edge_angle");
    l.edgeColor = ctx.color("edge_color");
    l.edgeLight = ctx.num("edge_light") != 0;
    l.shadowOn = ctx.num("shadow") != 0;
    l.shadowX = ctx.num("shadow_x");
    l.shadowY = ctx.num("shadow_y");
    l.shadowSoft = std::max(0.0, ctx.num("shadow_soft"));
    l.shadowColor = ctx.color("shadow_color");
    l.shadowOpacity = std::clamp(ctx.num("shadow_opacity"), 0.0, 1.0);
    l.glowOn = ctx.num("glow") != 0;
    l.glowRadius = std::max(0.0, ctx.num("glow_radius"));
    l.glowColor = ctx.color("glow_color");
    l.glowStrength = std::clamp(ctx.num("glow_strength"), 0.0, 1.0);
    return s;
}

QImage toImage(const Buf& b)
{
    if (b.isNull() || b.kind != Buf::Rgba) return {};
    return QImage(b.data(), b.w, b.h, b.stride(), QImage::Format_RGBA8888).copy();
}

bool evalText(NodeCtx& ctx, Buf* out)
{
    const TitleStyle st = styleOf(ctx);
    const double shown = visibleWeight(ctx);
    if (st.text.trimmed().isEmpty() || ctx.size.isEmpty() || shown <= 0) return false;
    const double s = ctx.scale;
    QFont font(st.fontFamily());
    font.setPixelSize(std::max(1, int(std::lround(st.size * s))));
    font.setWeight(st.bold ? QFont::Bold : QFont::Normal);
    font.setItalic(st.italic);
    QFont measure(st.fontFamily()); // block width in project pixels, measured as a title clip measures it
    measure.setPixelSize(std::max(1, int(std::lround(st.size))));
    measure.setBold(st.bold);
    measure.setItalic(st.italic);
    const QFontMetricsF fm(measure);
    double w = 1;
    for (const QString& line : st.text.split('\n')) w = std::max(w, fm.horizontalAdvance(line));
    const bool outline = st.outlineOn && st.outlineWidth > 0;
    Text::Look look;
    const bool styled = st.look.active();
    if (styled) {
        QImage texture;
        if (st.look.fill == TitleFill::Texture && !st.look.texture.isEmpty() && ctx.mediaPicture)
            texture = toImage(ctx.mediaPicture(st.look.texture, ctx.t));
        look = titleLook(st.look, st.color, s, texture);
    }
    const double W = ctx.size.width(), H = ctx.size.height();
    const double cx = ctx.num("x") * W, cy = ctx.num("y") * H;
    *out = ctx.take(Buf::Rgba);
    QRect area;
    auto layer = [&](bool outlineLayer) {
        Text::Params p;
        if (styled) {
            p.look = &look;
            p.lookBehind = outlineLayer || !outline;
            p.lookFill = !outlineLayer;
        }
        p.text = st.text;
        p.area = QRectF(cx - w * s / 2, cy - H / 2, w * s, H);
        p.font = font;
        p.halign = st.align == 0 ? 0 : st.align == 2 ? 2 : 1;
        p.valign = 1;
        p.fg = outlineLayer ? st.outlineColor : st.color;
        p.bg = st.boxOn && (outlineLayer || !outline) ? st.boxColor : QColor(Qt::transparent);
        p.pad = (st.boxOn ? st.boxPad : 0.0) * s;
        p.outlineColor = st.outlineColor;
        p.outline = (outlineLayer ? 2 * st.outlineWidth : 0.0) * s;
        p.room = (outline ? 2 * st.outlineWidth : 0.0) * s;
        area |= Text::bounds(p).toAlignedRect();
        Text::draw(out->data(), out->w, out->h, p);
    };
    if (outline) layer(true);
    layer(false);
    out->area = area & QRect(0, 0, out->w, out->h);
    fadeContent(*out, ctx.num("opacity") * shown);
    return !out->area.isEmpty();
}

// ---------- shadow ----------

bool evalShadow(NodeCtx& ctx, Buf* out)
{
    const Buf* src = ctx.input("src");
    if (!src || src->kind != Buf::Rgba) return false;
    const int w = src->w, h = src->h;
    const double opacity = std::clamp(ctx.num("opacity"), 0.0, 1.0);
    const QColor col = ctx.color("color");
    const int dx = int(std::lround(ctx.num("x") * ctx.scale)), dy = int(std::lround(ctx.num("y") * ctx.scale));
    const double soft = std::max(0.0, ctx.num("soft")) * ctx.scale;
    *out = ctx.take(Buf::Rgba);
    out->px = src->px;
    out->area = src->area;
    if (opacity <= 0 || col.alpha() == 0) return true; // no shadow: the input as it is
    // The shadow's plane: the input's alpha moved by the offset and blurred, only over the part it can reach
    const QRect content = src->contentArea();
    const int reach = int(std::ceil(soft)) + 1;
    const QRect sh = content.translated(dx, dy).adjusted(-reach, -reach, reach, reach) & QRect(0, 0, w, h);
    if (sh.isEmpty()) return true;
    const int pw = sh.width(), ph = sh.height();
    std::vector<uint8_t> plane(size_t(pw) * ph, 0);
    for (int y = 0; y < ph; ++y) {
        const int sy = sh.top() + y - dy;
        if (sy < 0 || sy >= h) continue;
        const uint8_t* row = src->data() + size_t(sy) * src->stride();
        uint8_t* dst = plane.data() + size_t(y) * pw;
        const int x0 = std::max(0, dx - sh.left()), x1 = std::min(pw, w + dx - sh.left());
        for (int x = x0; x < x1; ++x) dst[x] = row[(sh.left() + x - dx) * 4 + 3];
    }
    if (soft >= 1) Text::blurPlane(plane, pw, ph, soft);
    // src over the shadow (straight alpha)
    const int gain = int(std::lround(opacity * col.alpha() / 255.0 * 256)); // 0..256
    const int cr = col.red(), cg = col.green(), cb = col.blue();
    Compose::forRows(ph, 32, [&](int from, int to) {
        for (int y = from; y < to; ++y) {
            const uint8_t* pl = plane.data() + size_t(y) * pw;
            uint8_t* o = out->data() + size_t(sh.top() + y) * out->stride() + size_t(sh.left()) * 4;
            for (int x = 0; x < pw; ++x, o += 4) {
                const int ba = (pl[x] * gain) >> 8; // shadow alpha 0..255
                const int fa = o[3];
                if (!ba || fa == 255) continue;
                // alpha = fa + ba (1 - fa); colour = (f fa + b ba (1 - fa)) / alpha, all in units of 1/255
                const int bw = ba * (255 - fa);
                const int ao = fa * 255 + bw;
                o[0] = uint8_t((o[0] * fa * 255 + cr * bw + ao / 2) / ao);
                o[1] = uint8_t((o[1] * fa * 255 + cg * bw + ao / 2) / ao);
                o[2] = uint8_t((o[2] * fa * 255 + cb * bw + ao / 2) / ao);
                o[3] = uint8_t((ao + 127) / 255);
            }
        }
    });
    if (!src->area.isEmpty()) out->area = content | sh;
    return true;
}

// ---------- glitch ----------

// splitmix64 (public domain): a well mixed number from any 64-bit value
uint64_t mix(uint64_t x)
{
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}
struct Rng {
    uint64_t s;
    uint64_t next() { return s = mix(s); }
    double unit() { return double(next() >> 11) * (1.0 / 9007199254740992.0); } // 0..1
    double signedUnit() { return unit() * 2 - 1; }
};

bool evalGlitch(NodeCtx& ctx, Buf* out)
{
    const Buf* src = ctx.input("src");
    if (!src || src->kind != Buf::Rgba) return false;
    const double strength = std::clamp(ctx.num("strength"), 0.0, 1.0);
    *out = ctx.take(Buf::Rgba);
    if (strength <= 0) { // off: the input unchanged
        out->px = src->px;
        out->area = src->area;
        return true;
    }
    const int w = src->w, h = src->h;
    Rng rng{mix(uint64_t(std::llround(ctx.num("seed"))) * 0x100000001b3ull) ^ uint64_t(ctx.frameNo)};
    rng.next();
    // Horizontal shift of every row: a few shifted blocks (bands) plus single jittered lines
    std::vector<int> shift(size_t(h), 0);
    const double blocks = std::clamp(ctx.num("blocks"), 0.0, 1.0) * strength;
    const int bands = int(std::lround(blocks * 10));
    for (int i = 0; i < bands; ++i) {
        const int y0 = int(rng.unit() * h), bh = std::max(1, int((0.02 + 0.10 * rng.unit()) * h));
        const int dx = int(std::lround(rng.signedUnit() * 0.08 * blocks * w));
        for (int y = y0; y < std::min(h, y0 + bh); ++y) shift[y] += dx;
    }
    const double lines = std::clamp(ctx.num("lines"), 0.0, 1.0) * strength;
    if (lines > 0)
        for (int y = 0; y < h; ++y)
            if (rng.unit() < lines * 0.15) shift[y] += int(std::lround(rng.signedUnit() * 0.03 * w));
    const int split = int(std::lround(std::max(0.0, ctx.num("rgb")) * strength * ctx.scale));
    const int noise = int(std::lround(std::clamp(ctx.num("noise"), 0.0, 1.0) * strength * 80)); // +- per value
    const uint64_t noiseSeed = rng.next();
    Compose::forRows(h, 16, [&](int from, int to) {
        for (int y = from; y < to; ++y) {
            const uint8_t* row = src->data() + size_t(y) * src->stride();
            uint8_t* o = out->data() + size_t(y) * out->stride();
            const int d = shift[y];
            uint64_t n = mix(noiseSeed ^ uint64_t(y)) | 1;
            for (int x = 0; x < w; ++x, o += 4) {
                const int xg = std::min(w - 1, std::max(0, x - d));
                const int xr = std::min(w - 1, std::max(0, xg - split)), xb = std::min(w - 1, std::max(0, xg + split));
                const uint8_t* pr = row + xr * 4;
                const uint8_t* pg = row + xg * 4;
                const uint8_t* pb = row + xb * 4;
                // Split channels: each carries its own alpha (a red or blue ghost beside opaque letters shows)
                int r = pr[0], g = pg[1], b = pb[2];
                const int a = std::max({int(pr[3]), int(pg[3]), int(pb[3])});
                if (noise && a) {
                    n ^= n << 13;
                    n ^= n >> 7;
                    n ^= n << 17; // xorshift64
                    const int add = ((int(n & 0xff) - 128) * noise) >> 7;
                    r = std::min(255, std::max(0, r + add));
                    g = std::min(255, std::max(0, g + add));
                    b = std::min(255, std::max(0, b + add));
                }
                o[0] = uint8_t(r);
                o[1] = uint8_t(g);
                o[2] = uint8_t(b);
                o[3] = uint8_t(a);
            }
        }
    });
    out->area = QRect(); // rows may move anywhere: the whole picture
    return true;
}

// ---------- outline ----------

// Coverage in 0..255 from squared Euclidean distance d2 to the seed boundary:
// pixel centers lie 0.5 px from the inter-pixel edge, so a band of width `bandW` fills d <= bandW completely and
// ramps smoothly over [bandW, bandW + 1] for anti-aliasing (skips sqrt outside the 1-px border ring).
inline uint8_t outlineCov(int32_t d2, int32_t fullSq, double limit, int32_t limitSq)
{
    if (d2 <= fullSq) return 255;
    if (d2 >= limitSq) return 0;
    const double cov = std::clamp(limit - std::sqrt(double(d2)), 0.0, 1.0);
    return uint8_t(std::lround(cov * 255.0));
}

bool evalOutline(NodeCtx& ctx, Buf* out)
{
    const Buf* src = ctx.input("src");
    if (!src || (src->kind != Buf::Rgba && src->kind != Buf::Mask)) return false;
    const int w = src->w, h = src->h;
    const bool isRgba = src->kind == Buf::Rgba;
    const double widthPx = std::max(0.0, ctx.num("width")) * ctx.scale;
    const double softPx = std::max(0.0, ctx.num("soft")) * ctx.scale;
    const double opacity = std::clamp(ctx.num("opacity"), 0.0, 1.0);
    const QColor col = ctx.color("color");
    const int pos = std::clamp(int(ctx.num("position")), 0, 2); // 0 = outside, 1 = inside, 2 = center

    *out = ctx.take(Buf::Rgba);
    if (isRgba) {
        out->px = src->px;
        out->area = src->area;
    } else {
        out->area = QRect();
    }
    if (widthPx <= 0 || opacity <= 0 || col.alpha() == 0) return true;

    const QRect content = src->contentArea() & QRect(0, 0, w, h);
    if (content.isEmpty()) return true;
    const double outWidth = pos == 0 ? widthPx : pos == 2 ? widthPx * 0.5 : 0.0;
    const double inWidth = pos == 1 ? widthPx : pos == 2 ? widthPx * 0.5 : 0.0;
    const int softReach = softPx >= 1.0 ? int(std::ceil(softPx)) + 1 : 0;
    const int pad = int(std::ceil(outWidth)) + softReach + 2;
    const QRect roi = content.adjusted(-pad, -pad, pad, pad) & QRect(0, 0, w, h);
    if (roi.isEmpty()) return true;

    const int pw = roi.width(), ph = roi.height();
    const size_t pn = size_t(pw) * ph;
    // Scratch kept per calling thread (no page faults per frame). The row jobs below run on other threads, where the
    // name of a thread_local would be THEIR (empty) copy: so the lambdas use these references to the caller's ones.
    thread_local std::vector<uint8_t> alphaTL, solidTL, nonSolidTL, bandTL;
    thread_local std::vector<int32_t> dOutTL, dInTL;
    std::vector<uint8_t>&alpha = alphaTL, &solid = solidTL, &nonSolid = nonSolidTL, &band = bandTL;
    std::vector<int32_t>&dOut = dOutTL, &dIn = dInTL;
    alpha.resize(pn);
    solid.resize(pn);
    band.resize(pn);
    const int minRows = std::max(1, 32768 / std::max(1, pw));

    Compose::forRows(ph, minRows, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const int sy = roi.top() + y;
            uint8_t* aRow = alpha.data() + size_t(y) * pw;
            uint8_t* sRow = solid.data() + size_t(y) * pw;
            if (isRgba) {
                const uint8_t* p = src->data() + size_t(sy) * src->stride() + size_t(roi.left()) * 4;
                for (int x = 0; x < pw; ++x) {
                    const uint8_t a = p[x * 4 + 3];
                    aRow[x] = a;
                    sRow[x] = a >= 128 ? 1 : 0;
                }
            } else {
                const uint8_t* p = src->data() + size_t(sy) * src->stride() + size_t(roi.left());
                for (int x = 0; x < pw; ++x) {
                    const uint8_t a = p[x];
                    aRow[x] = a;
                    sRow[x] = a >= 128 ? 1 : 0;
                }
            }
        }
    });

    if (pos == 0) { // outside: dilated solid silhouette blurred if soft, composited under src
        const double limit = outWidth + 1.0;
        const int32_t fullSq = int32_t(std::floor(outWidth * outWidth));
        const int32_t limitSq = int32_t(std::ceil(limit * limit));
        const int cap = int(std::ceil(limit)) + 1;
        if (dOut.size() < pn) dOut.resize(pn);
        if (!Distance::squaredEdt(solid.data(), pw, ph, cap, dOut.data())) return true;
        Compose::forRows(ph, minRows, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                const int32_t* d = dOut.data() + size_t(y) * pw;
                uint8_t* b = band.data() + size_t(y) * pw;
                for (int x = 0; x < pw; ++x) b[x] = outlineCov(d[x], fullSq, limit, limitSq);
            }
        });
    } else if (pos == 1) { // inside: distance from non-solid pixels inward, clipped to src alpha
        nonSolid.resize(pn);
        Compose::forRows(ph, minRows, [&](int y0, int y1) {
            for (size_t i = size_t(y0) * pw, e = size_t(y1) * pw; i < e; ++i) nonSolid[i] = solid[i] ? 0 : 1;
        });
        const double limit = inWidth + 1.0;
        const int32_t fullSq = int32_t(std::floor(inWidth * inWidth));
        const int32_t limitSq = int32_t(std::ceil(limit * limit));
        const int cap = int(std::ceil(limit)) + 1;
        if (dIn.size() < pn) dIn.resize(pn);
        if (!Distance::squaredEdt(nonSolid.data(), pw, ph, cap, dIn.data())) return true;
        Compose::forRows(ph, minRows, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                const int32_t* d = dIn.data() + size_t(y) * pw;
                uint8_t* b = band.data() + size_t(y) * pw;
                for (int x = 0; x < pw; ++x) b[x] = outlineCov(d[x], fullSq, limit, limitSq);
            }
        });
    } else { // center: half width outside + half width inside, meeting smoothly across the alpha edge
        nonSolid.resize(pn);
        Compose::forRows(ph, minRows, [&](int y0, int y1) {
            for (size_t i = size_t(y0) * pw, e = size_t(y1) * pw; i < e; ++i) nonSolid[i] = solid[i] ? 0 : 1;
        });
        const double half = widthPx * 0.5;
        const double limit = half + 1.0;
        const int32_t fullSq = int32_t(std::floor(half * half));
        const int32_t limitSq = int32_t(std::ceil(limit * limit));
        const int cap = int(std::ceil(limit)) + 1;
        if (dOut.size() < pn) dOut.resize(pn);
        if (dIn.size() < pn) dIn.resize(pn);
        if (!Distance::squaredEdt(solid.data(), pw, ph, cap, dOut.data())) return true;
        if (!Distance::squaredEdt(nonSolid.data(), pw, ph, cap, dIn.data())) return true;
        Compose::forRows(ph, minRows, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                const uint8_t* s = solid.data() + size_t(y) * pw;
                const int32_t* doRow = dOut.data() + size_t(y) * pw;
                const int32_t* diRow = dIn.data() + size_t(y) * pw;
                uint8_t* b = band.data() + size_t(y) * pw;
                for (int x = 0; x < pw; ++x) b[x] = outlineCov(s[x] ? diRow[x] : doRow[x], fullSq, limit, limitSq);
            }
        });
    }

    if (softPx >= 1.0) Text::blurPlane(band, pw, ph, softPx);

    const int gain = int(std::lround(opacity * col.alpha() / 255.0 * 256)); // 0..256
    const int cr = col.red(), cg = col.green(), cb = col.blue();
    Compose::forRows(ph, 32, [&](int from, int to) {
        for (int y = from; y < to; ++y) {
            const uint8_t* pl = band.data() + size_t(y) * pw;
            const uint8_t* al = alpha.data() + size_t(y) * pw;
            uint8_t* o = out->data() + size_t(roi.top() + y) * out->stride() + size_t(roi.left()) * 4;
            if (!isRgba) { // mask input: output only the outline band in the chosen color
                for (int x = 0; x < pw; ++x, o += 4) {
                    int b = pl[x];
                    if (pos == 0) b = (b * (255 - al[x]) + 127) / 255;
                    else if (pos == 1) b = (b * al[x] + 127) / 255;
                    const int oa = (b * gain) >> 8;
                    if (!oa) continue;
                    o[0] = uint8_t(cr);
                    o[1] = uint8_t(cg);
                    o[2] = uint8_t(cb);
                    o[3] = uint8_t(oa);
                }
            } else if (pos == 0) { // outside: src over outline (straight alpha)
                for (int x = 0; x < pw; ++x, o += 4) {
                    const int ba = (pl[x] * gain) >> 8;
                    const int fa = o[3];
                    if (!ba || fa == 255) continue;
                    const int bw = ba * (255 - fa);
                    const int ao = fa * 255 + bw;
                    o[0] = uint8_t((o[0] * fa * 255 + cr * bw + ao / 2) / ao);
                    o[1] = uint8_t((o[1] * fa * 255 + cg * bw + ao / 2) / ao);
                    o[2] = uint8_t((o[2] * fa * 255 + cb * bw + ao / 2) / ao);
                    o[3] = uint8_t((ao + 127) / 255);
                }
            } else if (pos == 1) { // inside: outline over src, clipped to src alpha (source-atop)
                for (int x = 0; x < pw; ++x, o += 4) {
                    if (!o[3]) continue;
                    const int oa = (pl[x] * gain) >> 8;
                    if (!oa) continue;
                    const int inv = 255 - oa;
                    o[0] = uint8_t((o[0] * inv + cr * oa + 127) / 255);
                    o[1] = uint8_t((o[1] * inv + cg * oa + 127) / 255);
                    o[2] = uint8_t((o[2] * inv + cb * oa + 127) / 255);
                }
            } else { // center: outline over src (straight alpha)
                for (int x = 0; x < pw; ++x, o += 4) {
                    const int fa = (pl[x] * gain) >> 8;
                    if (!fa) continue;
                    const int ba = o[3];
                    if (fa == 255 || !ba) {
                        o[0] = uint8_t(cr);
                        o[1] = uint8_t(cg);
                        o[2] = uint8_t(cb);
                        o[3] = uint8_t(fa);
                        continue;
                    }
                    const int bw = ba * (255 - fa);
                    const int ao = fa * 255 + bw;
                    o[0] = uint8_t((cr * fa * 255 + o[0] * bw + ao / 2) / ao);
                    o[1] = uint8_t((cg * fa * 255 + o[1] * bw + ao / 2) / ao);
                    o[2] = uint8_t((cb * fa * 255 + o[2] * bw + ao / 2) / ao);
                    o[3] = uint8_t((ao + 127) / 255);
                }
            }
        }
    });
    if (!src->area.isEmpty()) out->area = isRgba ? (pos == 1 ? content : (content | roi)) : roi;
    return true;
}

// ---------- light_wrap ----------

bool evalLightWrap(NodeCtx& ctx, Buf* out)
{
    const Buf* fg = ctx.input("fg");
    if (!fg || fg->kind != Buf::Rgba) return false;
    const int w = fg->w, h = fg->h;
    *out = ctx.take(Buf::Rgba);
    out->px = fg->px;
    out->area = fg->area;

    const double strength = std::clamp(ctx.num("strength"), 0.0, 1.0);
    const Buf* bg = ctx.input("bg");
    const double widthPx = std::max(0.0, ctx.num("width")) * ctx.scale;
    if (strength <= 0 || widthPx <= 0 || !bg || bg->kind != Buf::Rgba || bg->w != w || bg->h != h) return true;

    const bool screen = ctx.num("mode") < 0.5; // 0 = screen, 1 = normal

    // B = bg blurred by width / 2
    Buf blurredBg = ctx.take(Buf::Rgba);
    bool bgPooled = blurredBg.w == w && blurredBg.h == h && blurredBg.kind == Buf::Rgba;
    if (!bgPooled) {
        if (ctx.give) ctx.give(std::move(blurredBg));
        blurredBg = Buf(Buf::Rgba, w, h);
    }
    blurredBg.px = bg->px;
    VideoEffects::gaussian(blurredBg.data(), w, h, widthPx * 0.5);

    // blur(fg alpha, width) in bands on threads (same three-box Gaussian as matte_tune)
    Buf alphaBuf = ctx.take(Buf::Mask);
    bool alphaPooled = alphaBuf.w == w && alphaBuf.h == h && alphaBuf.kind == Buf::Mask;
    if (!alphaPooled) {
        if (ctx.give) ctx.give(std::move(alphaBuf));
        alphaBuf = Buf(Buf::Mask, w, h);
    }
    uint8_t* alphaPlane = alphaBuf.data();
    const uint8_t* fgData = fg->data();
    Compose::forRows(h, 32, [&](int y0, int y1) {
        for (size_t i = size_t(y0) * w, e = size_t(y1) * w; i < e; ++i) alphaPlane[i] = fgData[i * 4 + 3];
    });
    int radii[3];
    // sigma = width / 3: the blurred edge reaches about `width` into the foreground (a Gaussian's ~3 sigma)
    if (VideoEffects::matteBlurRadii(widthPx / 3.0, radii)) {
        Buf tmpBuf = ctx.take(Buf::Mask);
        bool tmpPooled = tmpBuf.w == w && tmpBuf.h == h && tmpBuf.kind == Buf::Mask;
        if (!tmpPooled) {
            if (ctx.give) ctx.give(std::move(tmpBuf));
            tmpBuf = Buf(Buf::Mask, w, h);
        }
        uint8_t* tmp = tmpBuf.data();
        constexpr int kCols = 256;
        for (const int r : radii) {
            Compose::forRows(h, 32, [&](int y0, int y1) {
                VideoEffects::matteBoxRows(alphaPlane + size_t(y0) * w, tmp + size_t(y0) * w, w, y1 - y0, r);
            });
            Compose::forRows((w + kCols - 1) / kCols, 1, [&](int b0, int b1) {
                VideoEffects::matteBoxCols(tmp, alphaPlane, w, h, b0 * kCols, b1 * kCols, r);
            });
        }
        if (tmpPooled && ctx.give) ctx.give(std::move(tmpBuf));
    }

    // E = fg alpha * (1 - blur(fg alpha, width)); fg color = mix/screen(fg, B, E * strength), alpha unchanged
    const QRect content = fg->contentArea() & QRect(0, 0, w, h);
    const float str = float(strength);
    constexpr float inv255 = 1.0f / 255.0f;
    if (!content.isEmpty()) {
        Compose::forRows(content.height(), 32, [&](int r0, int r1) {
            for (int row = r0; row < r1; ++row) {
                const int y = content.top() + row;
                const uint8_t* aBlur = alphaPlane + size_t(y) * w + content.left();
                const uint8_t* bRow = blurredBg.data() + size_t(y) * blurredBg.stride() + size_t(content.left()) * 4;
                uint8_t* o = out->data() + size_t(y) * out->stride() + size_t(content.left()) * 4;
                const int cw = content.width();
                for (int x = 0; x < cw; ++x, o += 4, bRow += 4) {
                    const int fa = o[3];
                    if (!fa) continue;
                    const int invBlur = 255 - aBlur[x];
                    if (!invBlur) continue;
                    const int ba = bRow[3];
                    if (!ba) continue;
                    const float weight = (fa * inv255) * (invBlur * inv255) * (ba * inv255) * str;
                    for (int c = 0; c < 3; ++c) {
                        const float f = o[c] * inv255;
                        const float b = bRow[c] * inv255;
                        const float target = screen ? Blend::channel(Blend::Screen, f, b) : b;
                        const float res = f + (target - f) * weight;
                        o[c] = uint8_t(std::clamp(int(std::lround(res * 255.0f)), 0, 255));
                    }
                }
            }
        });
    }

    if (alphaPooled && ctx.give) ctx.give(std::move(alphaBuf));
    if (bgPooled && ctx.give) ctx.give(std::move(blurredBg));
    return true;
}

// ---------- aura ----------

// Smooth value noise in 0..1 (hash of the lattice corners, smoothstep between them) and three octaves of it
inline double latticeHash(int x, int y, uint64_t seed)
{
    return double(mix(seed ^ (uint64_t(uint32_t(x)) * 0x9e3779b1ull) ^ (uint64_t(uint32_t(y)) << 32)) >> 11)
           * (1.0 / 9007199254740992.0);
}
double valueNoise(double x, double y, uint64_t seed)
{
    const double fx = std::floor(x), fy = std::floor(y);
    const int ix = int(fx), iy = int(fy);
    double u = x - fx, v = y - fy;
    u = u * u * (3 - 2 * u);
    v = v * v * (3 - 2 * v);
    const double a = latticeHash(ix, iy, seed), b = latticeHash(ix + 1, iy, seed);
    const double c = latticeHash(ix, iy + 1, seed), d = latticeHash(ix + 1, iy + 1, seed);
    return (a + (b - a) * u) + ((c + (d - c) * u) - (a + (b - a) * u)) * v;
}
double fbm3(double x, double y, uint64_t seed)
{
    return (valueNoise(x, y, seed) * 4 + valueNoise(x * 2.03, y * 2.03, seed + 1) * 2
            + valueNoise(x * 4.1, y * 4.1, seed + 2))
           / 7.0;
}

// A glow that hugs the outline of `src` (the power-up look of dance edits): a wide soft glow in `color`, a thin bright
// core in `core_color` right at the edge, and with `flicker` flames that rise (`rise` px/s) and lick upwards. Drawn
// outside the subject only; output picture = src over the aura, aura = the glow alone (for a merge in add/screen).
bool evalAura(NodeCtx& ctx, Buf* out)
{
    const Buf* src = ctx.input("src");
    if (!src || (src->kind != Buf::Rgba && src->kind != Buf::Mask)) return false;
    const int w = src->w, h = src->h;
    const bool isRgba = src->kind == Buf::Rgba;
    const bool auraOnly = !isRgba || ctx.num("output") >= 0.5; // 0 = picture, 1 = aura
    const double strength = std::clamp(ctx.num("strength"), 0.0, 2.0);
    const double widthPx = std::max(0.0, ctx.num("width")) * ctx.scale;
    const double corePx = std::max(0.0, ctx.num("core")) * ctx.scale;
    const double flicker = std::clamp(ctx.num("flicker"), 0.0, 1.0);
    const double risePx = ctx.num("rise") * ctx.scale;
    const double sizePx = std::max(2.0, ctx.num("size") * ctx.scale);
    const QColor col = ctx.color("color"), coreCol = ctx.color("core_color");

    *out = ctx.take(Buf::Rgba);
    if (isRgba && !auraOnly) {
        out->px = src->px;
        out->area = src->area;
    } else {
        out->area = QRect();
    }
    if (strength <= 0 || (widthPx <= 0 && corePx <= 0)) return true;
    // Where the subject really is (a cut-out often fills only part of a picture that claims to be whole): the aura is
    // computed around it only
    QRect content;
    {
        const QRect claimed = src->contentArea() & QRect(0, 0, w, h);
        const int chs = src->channels();
        int x0 = w, x1 = -1, y0 = h, y1 = -1;
        for (int y = claimed.top(); y <= claimed.bottom(); ++y) {
            const uint8_t* p = src->data() + size_t(y) * src->stride() + chs - 1;
            int first = -1, last = -1;
            for (int x = claimed.left(); x <= claimed.right(); ++x)
                if (p[size_t(x) * chs]) {
                    if (first < 0) first = x;
                    last = x;
                }
            if (first < 0) continue;
            x0 = std::min(x0, first), x1 = std::max(x1, last), y0 = std::min(y0, y), y1 = y;
        }
        if (x1 < 0) return true; // nothing to glow around
        content = QRect(QPoint(x0, y0), QPoint(x1, y1));
    }

    // Room around the subject: the glow's reach plus the sideways sway of the flames, the core's reach, more above
    // (flames rise). The glow and the flame noise live on a coarser grid of f x f cells, aligned to the picture so a
    // moving subject does not make the grid shimmer.
    const int f = std::clamp(int(widthPx / 12), 1, 6);
    const int reachPx = int(std::ceil(std::max(widthPx * 1.2 + flicker * widthPx * 0.35, corePx * 2))) + 2 + f;
    const int lift = int(std::ceil(flicker * widthPx * 0.9));
    QRect roi = content.adjusted(-reachPx, -reachPx - lift, reachPx, reachPx) & QRect(0, 0, w, h);
    roi.setLeft(roi.left() / f * f);
    roi.setTop(roi.top() / f * f);
    const int pw = roi.width(), ph = roi.height();
    const size_t pn = size_t(pw) * ph;
    thread_local std::vector<uint8_t> alphaTL, wideTL, tightTL, coreTL;
    std::vector<uint8_t>&alpha = alphaTL, &wide = wideTL, &tight = tightTL, &coreBand = coreTL;
    alpha.resize(pn);
    const int ch = src->channels();
    Compose::forRows(ph, 32, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const uint8_t* p = src->data() + size_t(roi.top() + y) * src->stride() + size_t(roi.left()) * ch;
            uint8_t* a = alpha.data() + size_t(y) * pw;
            for (int x = 0; x < pw; ++x) a[x] = p[x * ch + ch - 1];
        }
    });
    // The glow is soft: it and the flame noise are computed on a coarser grid (f x f pixels per cell) and read back
    // smoothly - a 1080x1920 frame costs a fraction of the full-size blurs. Only the thin core needs every pixel.
    const int sw = (pw + f - 1) / f, sh = (ph + f - 1) / f;
    const size_t sn = size_t(sw) * sh;
    thread_local std::vector<float> n1TL, n2TL;
    std::vector<float>&n1 = n1TL, &n2 = n2TL;
    wide.assign(sn, 0);
    for (int y = 0; y < ph; ++y) {
        const uint8_t* a = alpha.data() + size_t(y) * pw;
        uint8_t* row = wide.data() + size_t(y / f) * sw;
        for (int x = 0; x < pw; ++x) row[x / f] = std::max(row[x / f], a[x]); // a cell counts when any of it is solid
    }
    tight = wide;
    if (widthPx >= 1) {
        Text::blurPlane(wide, sw, sh, std::max(3.0, widthPx * 1.1 / f)); // 3 = its smallest step
        Text::blurPlane(tight, sw, sh, std::max(3.0, widthPx * 0.25 / f));
    } else {
        std::fill(wide.begin(), wide.end(), 0);
        std::fill(tight.begin(), tight.end(), 0);
    }
    coreBand = alpha;
    if (corePx >= 1) Text::blurPlane(coreBand, pw, ph, std::max(3.0, corePx * 2)); // reach of the core about its width
    else std::fill(coreBand.begin(), coreBand.end(), 0);

    const double tSec = ctx.fps > 0 ? ctx.t / ctx.fps : 0;
    const uint64_t seed = mix(uint64_t(std::llround(ctx.num("seed"))) + 0x51ed270b27aull);
    if (flicker > 0) {
        n1.resize(sn);
        n2.resize(sn);
        Compose::forRows(sh, 8, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y)
                for (int x = 0; x < sw; ++x) {
                    // Picture coordinates (not ROI ones): the flames stay put when the ROI changes
                    // at the cell's centre, where `sample` puts it
                    const double gx = (roi.left() + (x + 0.5) * f) / sizePx;
                    const double gy = (roi.top() + (y + 0.5) * f + risePx * tSec) / sizePx;
                    n1[size_t(y) * sw + x] = float(fbm3(gx * 1.6, gy * 0.7, seed)); // tall tongues
                    n2[size_t(y) * sw + x] = float(fbm3(gx * 1.1 + 17.3, gy * 0.9, seed + 7));
                }
        });
    }
    const double dispX = flicker * widthPx * 0.35, dispY = flicker * widthPx * 0.9;
    const int cr = col.red(), cg = col.green(), cb = col.blue();
    const int kr = coreCol.red(), kg = coreCol.green(), kb = coreCol.blue();
    const double colA = col.alphaF() * strength, coreA = coreCol.alphaF() * strength;

    // Bilinear read of a coarse plane at full-resolution ROI coordinates (x, y may lie outside: clamped)
    auto sample = [&](const auto& plane, double x, double y) -> double {
        const double gx = std::clamp((x + 0.5) / f - 0.5, 0.0, double(sw - 1));
        const double gy = std::clamp((y + 0.5) / f - 0.5, 0.0, double(sh - 1));
        const int x0 = int(gx), y0 = int(gy), x1 = std::min(x0 + 1, sw - 1), y1 = std::min(y0 + 1, sh - 1);
        const double u = gx - x0, v = gy - y0;
        const double top = plane[size_t(y0) * sw + x0] * (1 - u) + plane[size_t(y0) * sw + x1] * u;
        const double bottom = plane[size_t(y1) * sw + x0] * (1 - u) + plane[size_t(y1) * sw + x1] * u;
        return top * (1 - v) + bottom * v;
    };
    // Glow from the two blurs; the square root keeps it strong further out (a halo, not a thin rim)
    auto glowAt = [&](double x, double y) -> double {
        const double g = (sample(wide, x, y) * 1.2 + sample(tight, x, y) * 0.8) / 255.0;
        return std::min(1.0, std::sqrt(std::max(0.0, g)) * 1.1);
    };
    Compose::forRows(ph, 16, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const uint8_t* a = alpha.data() + size_t(y) * pw;
            const uint8_t* k = coreBand.data() + size_t(y) * pw;
            uint8_t* o = out->data() + size_t(roi.top() + y) * out->stride() + size_t(roi.left()) * 4;
            for (int x = 0; x < pw; ++x, o += 4) {
                const int sa = a[x];
                if (sa == 255) continue; // inside the subject: nothing of the aura shows
                double g;
                if (flicker > 0) {
                    const double t1 = sample(n1, x, y), t2 = sample(n2, x, y);
                    // Read the glow from lower down: it is carried upwards; then cut it into tongues
                    g = glowAt(x + (t2 - 0.5) * 2 * dispX, y + t1 * dispY);
                    g *= (1 - 0.6 * flicker) + 1.3 * flicker * t1 * t1;
                } else {
                    g = glowAt(x, y);
                }
                // Only the aura: kept off the subject. With the picture the subject is laid over it below (doing both
                // would weaken it twice at a soft edge: a see-through seam)
                const double outside = auraOnly ? (255 - sa) / 255.0 : 1.0;
                const double ga = std::clamp(g * colA * outside, 0.0, 1.0);
                const double ka = std::clamp(k[x] / 255.0 * 6 * outside * coreA, 0.0, 1.0);
                const double aa = std::max(ga, ka);
                if (aa <= 0.002) continue;
                const double kw = ka / aa; // how much of the core color
                const int ar = int(std::lround(cr + (kr - cr) * kw)), ag = int(std::lround(cg + (kg - cg) * kw)),
                          ab = int(std::lround(cb + (kb - cb) * kw));
                const int ba = int(std::lround(aa * 255));
                const int fa = auraOnly ? 0 : o[3];
                if (fa == 255) continue;
                // subject (o) over the aura, straight alpha
                const int bw = ba * (255 - fa);
                const int ao = fa * 255 + bw;
                if (!ao) continue;
                o[0] = uint8_t((o[0] * fa * 255 + ar * bw + ao / 2) / ao);
                o[1] = uint8_t((o[1] * fa * 255 + ag * bw + ao / 2) / ao);
                o[2] = uint8_t((o[2] * fa * 255 + ab * bw + ao / 2) / ao);
                o[3] = uint8_t((ao + 127) / 255);
            }
        }
    });
    out->area = auraOnly ? roi : (content | roi); // nothing outside: later nodes may skip it
    return true;
}

// ---------- sparkle ----------

// A number in 0..1 from the seed, a particle and which of its values (deterministic, no state)
inline double hash01(uint64_t seed, int64_t particle, int which)
{
    return double(mix(seed ^ (uint64_t(particle) * 0x9e3779b97f4a7c15ull) ^ (uint64_t(which) * 0xd1b54a32d192ed03ull))
                  >> 11)
           * (1.0 / 9007199254740992.0);
}
inline double smooth01(double e0, double e1, double x)
{
    const double t = std::clamp((x - e0) / (e1 - e0), 0.0, 1.0);
    return t * t * (3 - 2 * t);
}

// Glowing dots and 4-pointed star twinkles around `src` (the sparkle look of dance edits). Every particle's state is
// computed from the time alone: birth slots at a fixed rate, of which count / cap hold a particle (by hash); it lives
// about `life` seconds, starts near the outline (around outline), on the shape (area) or anywhere (frame), drifts up by
// `rise` px/s and outwards, fades in and out; stars pulse in size. Same time + seed = same picture. Count is read at
// the current time (the node sees no other): a keyframed count adds or removes particles, fading, never moves them.
bool evalSparkle(NodeCtx& ctx, Buf* out)
{
    const Buf* src = ctx.input("src");
    if (!src || (src->kind != Buf::Rgba && src->kind != Buf::Mask)) return false;
    const int w = src->w, h = src->h;
    const bool isRgba = src->kind == Buf::Rgba;
    const bool sparklesOnly = !isRgba || ctx.num("output") >= 0.5; // 0 = picture, 1 = sparkles
    const int around = std::clamp(int(std::lround(ctx.num("around"))), 0, 2); // outline, area, frame
    const double count = std::clamp(ctx.num("count"), 0.0, 2000.0);
    const double life = std::clamp(ctx.num("life"), 0.05, 20.0);
    const double sizePx = std::max(0.0, ctx.num("size")) * ctx.scale;
    const double risePx = ctx.num("rise") * ctx.scale;
    const double spreadPx = std::max(0.0, ctx.num("spread")) * ctx.scale;
    const double starShare = std::clamp(ctx.num("star_share"), 0.0, 1.0);
    const QColor col = ctx.color("color");

    *out = ctx.take(Buf::Rgba);
    if (!sparklesOnly) {
        out->px = src->px;
        out->area = src->area;
    } else {
        out->area = QRect();
    }
    if (count <= 0 || sizePx <= 0 || col.alpha() == 0) return true;

    // Where particles start: every particle has its own point in the picture (from its hash, in picture coordinates)
    // and starts at the outline cell nearest to it, moved towards its point by up to `spread`. A shape that moves a
    // little moves its particles a little; parts that stay keep theirs. The outline lives on a grid of g x g cells.
    const int g = std::clamp(int(std::lround(std::min(w, h) / 160.0)), 2, 12);
    const int gw = (w + g - 1) / g, gh = (h + g - 1) / g;
    const int chs = src->channels();
    auto alphaAt = [&](int x, int y) { return src->data()[size_t(y) * src->stride() + size_t(x) * chs + chs - 1]; };
    const QRect claimed = src->contentArea() & QRect(0, 0, w, h);
    thread_local std::vector<uint8_t> solidTL, emptyTL;
    thread_local std::vector<int32_t> nearestTL;
    std::vector<uint8_t>&solid = solidTL, &empty = emptyTL;
    std::vector<int32_t>& nearest = nearestTL; // per cell: the nearest outline cell (-1 = none)
    bool anySeed = false;
    if (around != 2) {
        if (claimed.isEmpty()) return true;
        solid.assign(size_t(gw) * gh, 0);
        empty.assign(size_t(gw) * gh, 1); // outside the content area everything is empty
        const int cx0 = claimed.left() / g, cx1 = claimed.right() / g;
        const int cy0 = claimed.top() / g, cy1 = claimed.bottom() / g;
        Compose::forRows(cy1 - cy0 + 1, 4, [&](int r0, int r1) {
            for (int cy = cy0 + r0; cy < cy0 + r1; ++cy) {
                uint8_t* sRow = solid.data() + size_t(cy) * gw;
                uint8_t* eRow = empty.data() + size_t(cy) * gw;
                // a cell reaching out of the content area (but not out of the picture: the border is no edge) has
                // empty pixels; the others are empty only when a pixel says so
                const int yTop = cy * g, yBottom = std::min((cy + 1) * g, h) - 1;
                const bool rowOut = yTop < claimed.top() || yBottom > claimed.bottom();
                for (int cx = cx0; cx <= cx1; ++cx) {
                    const int xLeft = cx * g, xRight = std::min((cx + 1) * g, w) - 1;
                    eRow[cx] = rowOut || xLeft < claimed.left() || xRight > claimed.right();
                }
                for (int y = std::max(yTop, claimed.top()); y <= std::min(yBottom, claimed.bottom()); ++y) {
                    const uint8_t* p = src->data() + size_t(y) * src->stride() + chs - 1;
                    for (int x = claimed.left(); x <= claimed.right(); ++x)
                        (p[size_t(x) * chs] >= 128 ? sRow : eRow)[x / g] = 1;
                }
            }
        });
        // Outline cells: solid with an empty pixel or an empty neighbour (outside the picture is no neighbour)
        nearest.assign(size_t(gw) * gh, -1);
        bool anySolid = false;
        for (int cy = 0; cy < gh; ++cy)
            for (int cx = 0; cx < gw; ++cx) {
                const size_t i = size_t(cy) * gw + cx;
                if (!solid[i]) continue;
                anySolid = true;
                const bool edge = empty[i] || (cx > 0 && empty[i - 1]) || (cx + 1 < gw && empty[i + 1])
                                  || (cy > 0 && empty[i - gw]) || (cy + 1 < gh && empty[i + gw]);
                if (edge) nearest[i] = int32_t(i), anySeed = true;
            }
        if (!anySolid || (around == 0 && !anySeed)) return true; // nothing to sparkle around
        // Nearest outline cell for every cell: two raster passes (each cell takes the best of its neighbours')
        if (anySeed) {
            auto d2 = [&](int cx, int cy, int32_t s) {
                const int dx = cx - int(s % gw), dy = cy - int(s / gw);
                return dx * dx + dy * dy;
            };
            auto relax = [&](int cx, int cy, int nx, int ny) {
                if (nx < 0 || ny < 0 || nx >= gw || ny >= gh) return;
                const int32_t s = nearest[size_t(ny) * gw + nx];
                if (s < 0) return;
                int32_t& own = nearest[size_t(cy) * gw + cx];
                if (own < 0 || d2(cx, cy, s) < d2(cx, cy, own)) own = s;
            };
            for (int cy = 0; cy < gh; ++cy)
                for (int cx = 0; cx < gw; ++cx) {
                    relax(cx, cy, cx - 1, cy), relax(cx, cy, cx - 1, cy - 1);
                    relax(cx, cy, cx, cy - 1), relax(cx, cy, cx + 1, cy - 1);
                }
            for (int cy = gh - 1; cy >= 0; --cy)
                for (int cx = gw - 1; cx >= 0; --cx) {
                    relax(cx, cy, cx + 1, cy), relax(cx, cy, cx + 1, cy + 1);
                    relax(cx, cy, cx, cy + 1), relax(cx, cy, cx - 1, cy + 1);
                }
        }
    }
    auto solidAt = [&](double x, double y) {
        const int ix = std::clamp(int(x), 0, w - 1), iy = std::clamp(int(y), 0, h - 1);
        return claimed.contains(ix, iy) && alphaAt(ix, iy) >= 128;
    };

    const double tSec = ctx.fps > 0 ? ctx.t / ctx.fps : 0;
    const uint64_t seed = mix(uint64_t(std::llround(ctx.num("seed"))) + 0x5a4c1e7ull);
    // Birth slots at a fixed rate (count's upper limit); a slot holds a particle when its hash is below count / cap.
    // A higher count only adds particles (and a lower one removes some): keyframed counts keep the others in place.
    // Particles near the threshold are fainter, so ones that come and go with a changing count fade instead of popping.
    constexpr double kCap = 2000;
    const double share = count / kCap;
    const double slot = 1.0 / kCap;
    const int64_t kFirst = int64_t(std::floor((tSec - life) / slot)) - 1, kLast = int64_t(std::floor(tSec / slot));
    const float cr = col.red(), cg = col.green(), cb = col.blue();
    const double colA = col.alphaF();
    struct Particle {
        double x, y, strength, armLen, armW, glowS, coreS, haloS;
        QRect box;
        bool star;
    };
    thread_local std::vector<Particle> partsTL;
    std::vector<Particle>& parts = partsTL;
    parts.clear();
    QRect drawn;
    for (int64_t k = kFirst; k <= kLast; ++k) {
        if (((k - kFirst) & 1023) == 0 && ctx.cancelled()) return false;
        const double keep = hash01(seed, k, 13);
        if (keep >= share) continue;
        const double birth = (double(k) + hash01(seed, k, 0)) * slot;
        const double span = life * (0.7 + 0.3 * hash01(seed, k, 1));
        const double age = tSec - birth;
        if (age < 0 || age >= span) continue;
        const double fadeByCount = std::clamp((share - keep) / (0.15 * share), 0.0, 1.0);
        // Start point and the direction it drifts in (away from the shape)
        const double hx = hash01(seed, k, 10) * w, hy = hash01(seed, k, 11) * h;
        double x0 = hx, y0 = hy, ox, oy;
        const double ang = hash01(seed, k, 2) * 6.283185307179586;
        ox = std::cos(ang), oy = std::sin(ang);
        if (around != 2 && !(around == 1 && solidAt(hx, hy))) {
            const int32_t s = nearest[size_t(std::min(int(hy) / g, gh - 1)) * gw + std::min(int(hx) / g, gw - 1)];
            if (s < 0) continue;
            // somewhere in that outline cell, then towards the particle's own point by up to `spread`
            const double ex = (s % gw + 0.15 + 0.7 * hash01(seed, k, 14)) * g;
            const double ey = (s / gw + 0.15 + 0.7 * hash01(seed, k, 15)) * g;
            const double dx = hx - ex, dy = hy - ey, dl = std::hypot(dx, dy);
            const double r = spreadPx * hash01(seed, k, 16);
            if (dl > 1e-6) {
                const double f = std::min(1.0, r / dl);
                x0 = ex + dx * f, y0 = ey + dy * f;
                const double sign = solidAt(hx, hy) ? -1 : 1; // a point inside the shape: drift out the other way
                ox = sign * dx / dl, oy = sign * dy / dl;
            } else {
                x0 = ex, y0 = ey;
            }
        }
        const double a = age / span; // 0..1 of its life
        // Motion: up by rise (0.6..1.4 of it), outwards (up to 0.6 spread over its life), a little sideways sway
        const double outward = spreadPx * 0.6 * (0.3 + 0.7 * hash01(seed, k, 3)) * a;
        const double sway = std::sin(age * (2 + 2 * hash01(seed, k, 4)) + hash01(seed, k, 5) * 6.2832) * sizePx * 0.6;
        const double px = x0 + ox * outward + sway;
        const double py = y0 + oy * outward - risePx * (0.6 + 0.8 * hash01(seed, k, 6)) * age;
        // Fade in fast, out slowly; twinkle: stars pulse in size, dots in brightness
        const double env = smooth01(0, 0.15, a) * (1 - smooth01(0.5, 1, a)) * colA * fadeByCount;
        const double pulse = 0.5 + 0.5 * std::sin(6.283185307179586 * ((1.5 + 2 * hash01(seed, k, 7)) * age
                                                                         + hash01(seed, k, 8)));
        const bool star = hash01(seed, k, 9) < starShare;
        const double s = sizePx * (0.7 + 0.6 * hash01(seed, k, 12 + 48));
        double strength, reach;
        double armLen = 0, armW = 0, glowS = 0, coreS = 0, haloS = 0;
        if (star) {
            armLen = std::max(1.5, s * 2.5 * (0.55 + 0.45 * pulse));
            armW = std::max(0.5, armLen * 0.06);
            glowS = std::max(0.6, armLen * 0.16);
            haloS = std::max(1.0, armLen * 0.4);
            strength = env;
            reach = std::max(armLen, haloS * 3);
        } else {
            coreS = std::max(0.6, s * 0.35);
            haloS = std::max(0.9, s * 0.9);
            strength = env * (0.7 + 0.3 * pulse);
            reach = haloS * 3;
        }
        if (strength <= 0.002) continue;
        const QRect box = QRect(int(std::floor(px - reach)), int(std::floor(py - reach)), int(2 * reach) + 2,
                                int(2 * reach) + 2)
                          & QRect(0, 0, w, h);
        if (box.isEmpty()) continue;
        parts.push_back({px, py, strength, armLen, armW, glowS, coreS, haloS, box, star});
        drawn |= box;
    }
    // Drawn in bands of rows on threads; within a band in particle order (the same picture on any machine)
    Compose::forRows(h, 16, [&](int r0, int r1) {
        for (size_t n = 0; n < parts.size(); ++n) {
            if ((n & 63) == 63 && ctx.cancelled()) return;
            const Particle& q = parts[n];
            const int ya = std::max(q.box.top(), r0), yb = std::min(q.box.bottom(), r1 - 1);
            for (int y = ya; y <= yb; ++y) {
                uint8_t* o = out->data() + size_t(y) * out->stride() + size_t(q.box.left()) * 4;
                const double dy = y + 0.5 - q.y;
                for (int x = q.box.left(); x <= q.box.right(); ++x, o += 4) {
                    const double dx = x + 0.5 - q.x;
                    const double r2 = dx * dx + dy * dy;
                    double I;
                    if (q.star) {
                        double arm = 0;
                        const double ax = std::abs(dx) / q.armLen, ay = std::abs(dy) / q.armLen;
                        if (ax < 1) {
                            const double t = 1 - ax, ww = q.armW * (0.3 + 0.7 * t);
                            arm = std::max(arm, t * t * std::exp(-dy * dy / (2 * ww * ww)));
                        }
                        if (ay < 1) {
                            const double t = 1 - ay, ww = q.armW * (0.3 + 0.7 * t);
                            arm = std::max(arm, t * t * std::exp(-dx * dx / (2 * ww * ww)));
                        }
                        // combined like light (screen): full only at the very centre
                        I = 1 - (1 - arm) * (1 - std::exp(-r2 / (2 * q.glowS * q.glowS)))
                                    * (1 - 0.25 * std::exp(-r2 / (2 * q.haloS * q.haloS)));
                    } else {
                        I = 1 - (1 - std::exp(-r2 / (2 * q.coreS * q.coreS)))
                                    * (1 - 0.45 * std::exp(-r2 / (2 * q.haloS * q.haloS)));
                    }
                    const double sa = I * q.strength;
                    if (sa < 0.004) continue;
                    // white-hot in the middle, the color further out
                    const float hot = float(std::clamp((I - 0.55) * 2.2, 0.0, 1.0));
                    const float r = cr + (255 - cr) * hot, gr = cg + (255 - cg) * hot, b = cb + (255 - cb) * hot;
                    // the sparkle over what is there (straight alpha)
                    const float fa = float(sa), da = o[3] / 255.0f;
                    const float oa = fa + da * (1 - fa);
                    const float wd = da * (1 - fa);
                    o[0] = uint8_t(std::lround((r * fa + o[0] * wd) / oa));
                    o[1] = uint8_t(std::lround((gr * fa + o[1] * wd) / oa));
                    o[2] = uint8_t(std::lround((b * fa + o[2] * wd) / oa));
                    o[3] = uint8_t(std::lround(oa * 255));
                }
            }
        }
    });
    if (ctx.cancelled()) return false;
    // nothing outside: later nodes may skip it
    out->area = sparklesOnly ? drawn : (src->contentArea() | drawn);
    return true;
}

} // namespace

void registerStyleNodes(QVector<NodeType>& out)
{
    NodeType text;
    text.id = "text";
    text.name = T("Text");
    text.description = T("Text wie ein Titel-Clip: Schrift, Farbe, Umrandung, Füllung mit Verlauf oder Textur, "
                         "3D-Kante, Schatten und Glühen");
    text.params = textParams();
    text.isVarying = [](const NodeType&, const QVariantMap& values) { return rangeVaries(values); };
    text.eval = evalText;
    out << text;

    NodeType shadow;
    shadow.id = "shadow";
    shadow.name = T("Schatten");
    shadow.description = T("Schlagschatten aus der Deckkraft des Eingangs, darunter gelegt");
    shadow.inputs = {"src"};
    shadow.params = {num("x", N_("Versatz X"), 6, -1000, 1000, 0.5, 1), num("y", N_("Versatz Y"), 6, -1000, 1000, 0.5, 1),
                     num("soft", N_("Weichheit"), 6, 0, 500, 0.5, 1), color("color", N_("Farbe"), Qt::black),
                     num("opacity", N_("Deckkraft"), 0.6, 0, 1, 0.01, 2)};
    shadow.eval = evalShadow;
    out << shadow;

    NodeType glitch;
    glitch.id = "glitch";
    glitch.name = T("Glitch");
    glitch.description = T("Digitale Störung: Farbversatz, verschobene Blöcke, Zeilen, Rauschen; jedes Bild neu aus "
                           "dem Startwert. Stärke 0 = aus");
    glitch.inputs = {"src"};
    glitch.params = {num("strength", N_("Stärke"), 0.3, 0, 1, 0.01, 2), num("rgb", N_("Farbversatz"), 8, 0, 200, 0.5, 1),
                     num("blocks", N_("Blöcke"), 0.5, 0, 1, 0.01, 2), num("lines", N_("Zeilen"), 0.5, 0, 1, 0.01, 2),
                     num("noise", N_("Rauschen"), 0.2, 0, 1, 0.01, 2), num("seed", N_("Startwert"), 1, 0, 1e6, 1, 0)};
    glitch.varying = true;
    glitch.eval = evalGlitch;
    out << glitch;

    NodeType outline;
    outline.id = "outline";
    outline.name = T("Umrandung");
    outline.description = T("Kontur um die Deckkraft des Eingangs (Sticker-Look um freigestellte Personen, Rahmen um "
                            "eine Maske)");
    outline.inputs = {"src"};
    outline.params = {num("width", N_("Breite"), 12, 0, 200, 0.5, 1), color("color", N_("Farbe"), Qt::white),
                      choice("position", N_("Position"), {"outside", "inside", "center"},
                             {T("Außen"), T("Innen"), T("Mittig")}),
                      num("soft", N_("Weichheit"), 0, 0, 100, 0.5, 1), num("opacity", N_("Deckkraft"), 1, 0, 1, 0.01, 2)};
    outline.eval = evalOutline;
    out << outline;

    NodeType lightWrap;
    lightWrap.id = "light_wrap";
    lightWrap.name = T("Lichtsaum");
    lightWrap.description = T("Lässt Licht des neuen Hintergrunds weich um die Kante des freigestellten Vordergrunds "
                              "fließen (Alpha bleibt unverändert)");
    lightWrap.inputs = {"fg", "bg"};
    lightWrap.params = {num("width", N_("Breite"), 20, 1, 200, 0.5, 1),
                        num("strength", N_("Stärke"), 0.5, 0, 1, 0.01, 2),
                        choice("mode", N_("Modus"), {"screen", "normal"}, {T("Aufhellen"), T("Normal")})};
    lightWrap.eval = evalLightWrap;
    out << lightWrap;

    NodeType aura;
    aura.id = "aura";
    aura.name = T("Aura");
    aura.description = T("Leuchten, das sich eng um die Umrisse des Eingangs legt: breiter Schein, heller Kern an der "
                         "Kante, mit Flackern steigende Flammen (Power-up-Look bei freigestellten Personen)");
    aura.inputs = {"src"};
    aura.params = {color("color", N_("Farbe"), QColor(255, 120, 20)),
                   color("core_color", N_("Kernfarbe"), QColor(255, 250, 235)),
                   num("width", N_("Breite"), 40, 0, 400, 0.5, 1), num("core", N_("Kern"), 3, 0, 50, 0.5, 1),
                   num("strength", N_("Stärke"), 1, 0, 2, 0.01, 2), num("flicker", N_("Flackern"), 0.5, 0, 1, 0.01, 2),
                   num("rise", N_("Steigen"), 150, -1000, 1000, 1, 0), num("size", N_("Flammengröße"), 40, 2, 400, 0.5, 1),
                   num("seed", N_("Startwert"), 1, 0, 1e6, 1, 0),
                   choice("output", N_("Ausgabe"), {"picture", "aura"}, {T("Bild mit Aura"), T("Nur Aura")})};
    // moves by itself only while it flickers
    aura.isVarying = [](const NodeType& k, const QVariantMap& v) { return numValue(k, v, "flicker") > 0; };
    aura.eval = evalAura;
    out << aura;

    NodeType sparkle;
    sparkle.id = "sparkle";
    sparkle.name = T("Funkeln");
    sparkle.description = T("Leuchtende Punkte und vierzackige Sterne, die um die Umrisse des Eingangs entstehen, "
                            "aufsteigen und auf- und abblenden (Glitzer-Look bei freigestellten Personen). Anzahl = "
                            "neue Funken pro Sekunde, Lebensdauer in Sekunden, Streuung = Abstand zur Kante in Pixeln, "
                            "Sternanteil 0..1");
    sparkle.inputs = {"src"};
    sparkle.params = {color("color", N_("Farbe"), QColor(255, 214, 110)),
                      num("count", N_("Anzahl pro Sekunde"), 40, 0, 2000, 1, 0),
                      num("size", N_("Größe"), 5, 0.5, 100, 0.5, 1),
                      num("life", N_("Lebensdauer"), 1.2, 0.05, 20, 0.05, 2),
                      num("rise", N_("Steigen"), 60, -1000, 1000, 1, 0),
                      num("spread", N_("Streuung"), 25, 0, 500, 0.5, 1),
                      num("star_share", N_("Sternanteil"), 0.35, 0, 1, 0.01, 2),
                      choice("around", N_("Entstehen"), {"outline", "area", "frame"},
                             {T("An der Kante"), T("Auf der Form"), T("Im ganzen Bild")}),
                      num("seed", N_("Startwert"), 1, 0, 1e6, 1, 0),
                      choice("output", N_("Ausgabe"), {"picture", "sparkles"},
                             {T("Bild mit Funkeln"), T("Nur Funkeln")})};
    sparkle.varying = true; // the particles move with time
    sparkle.eval = evalSparkle;
    out << sparkle;
}

} // namespace Picture::Comp
