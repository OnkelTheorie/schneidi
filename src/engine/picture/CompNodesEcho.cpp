// SPDX-License-Identifier: AGPL-3.0-only
// Compositing node kind "echo": delayed, fading copies of the input trailing behind it (time echo, ghost trail,
// "echo clones" of a cut-out dancer).
//
// Copy k (1 = the newest) is the input as it was `k * delay` earlier (whole project frames, at least k frames): the
// engine evaluates the input's subgraph at that clip time (NodeCtx::inputAt: the clip's picture, keyframes and a
// cut-out's matte of then) or takes it from its picture history (playback and export made that frame already).
// Copies are laid from the oldest to the newest, each with opacity `opacity * falloff^(k-1)`, tinted towards `tint`
// by `tint_amount * k / count` (the oldest the most, fading to the plain picture), moved by k * (shift_x, shift_y)
// project pixels, in mode normal / add / screen; the current picture goes on top of all (output "picture") or is left
// out (output "echoes", e.g. for a merge behind something else). A copy before the clip's start shows nothing (also
// at a cut: the clip's own time never reaches into the clip before it). count 0 = the input unchanged.
#include "engine/picture/CompNodes.h"

#include "core/I18n.h"
#include "engine/video/Compose.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

namespace Picture::Comp {

namespace {

constexpr int kMaxCount = 8;
constexpr int kMinRows = 16;

EffectParam num(const char* key, const char* label, double def, double lo, double hi, double step, int decimals)
{
    EffectParam p;
    p.key = QString::fromLatin1(key);
    p.label = T(label);
    p.type = EffectParam::Double;
    p.defaultValue = def;
    p.min = lo;
    p.max = hi;
    p.step = step;
    p.decimals = decimals;
    return p;
}

struct Copy {
    std::shared_ptr<const Buf> pic;
    float alpha = 1;   // opacity of this copy
    float tint = 0;    // 0..1 towards the tint color
    int dx = 0, dy = 0; // output pixels
};

// Offset of copy k in whole frames: k * delay, at least k frames (copies never fall on the same frame)
int offsetFrames(int k, double delaySeconds, double fps)
{
    return std::max(k, int(std::lround(k * std::max(0.0, delaySeconds) * std::max(1.0, fps))));
}

bool evalEcho(NodeCtx& ctx, Buf* out)
{
    const Buf* src = ctx.input(QStringLiteral("src"));
    const int w = ctx.size.width(), h = ctx.size.height();
    if (!src || src->kind != Buf::Rgba || src->w != w || src->h != h) return false;
    const int count = std::clamp(int(std::lround(ctx.num(QStringLiteral("count")))), 0, kMaxCount);
    const bool echoesOnly = ctx.num(QStringLiteral("output")) >= 0.5;
    Buf b = ctx.take(Buf::Rgba);
    if (b.w != w || b.h != h) b = Buf(Buf::Rgba, w, h);
    if (count == 0) {
        if (!echoesOnly) {
            std::memcpy(b.data(), src->data(), src->px.size());
            b.area = src->area;
        }
        *out = std::move(b);
        return true;
    }

    const double delay = ctx.num(QStringLiteral("delay"));
    const double opacity = std::clamp(ctx.num(QStringLiteral("opacity")), 0.0, 1.0);
    const double falloff = std::clamp(ctx.num(QStringLiteral("falloff")), 0.0, 1.0);
    const double tintAmount = std::clamp(ctx.num(QStringLiteral("tint_amount")), 0.0, 1.0);
    const QColor tc = ctx.color(QStringLiteral("tint"));
    const float tint[3] = {float(tc.redF()), float(tc.greenF()), float(tc.blueF())};
    const double sx = ctx.num(QStringLiteral("shift_x")) * ctx.scale, sy = ctx.num(QStringLiteral("shift_y")) * ctx.scale;
    const int mode = int(std::lround(ctx.num(QStringLiteral("mode")))); // 0 normal, 1 add, 2 screen

    // Oldest first (laid first, the newest over it)
    std::vector<Copy> copies;
    for (int k = count; k >= 1; --k) {
        if (ctx.cancelled()) return false;
        const double a = opacity * std::pow(falloff, k - 1);
        if (a <= 0 || !ctx.inputAt) continue;
        const double when = std::floor(ctx.t + 1e-6) - offsetFrames(k, delay, ctx.fps);
        if (when < 0) continue; // before the clip's start
        std::shared_ptr<const Buf> pic = ctx.inputAt(QStringLiteral("src"), when);
        if (!pic || pic->kind != Buf::Rgba || pic->w != w || pic->h != h) continue;
        Copy c;
        c.pic = std::move(pic);
        c.alpha = float(a);
        c.tint = float(tintAmount * k / count);
        c.dx = int(std::lround(k * sx));
        c.dy = int(std::lround(k * sy));
        copies.push_back(std::move(c));
    }
    if (ctx.cancelled()) return false;

    uint8_t* d = b.data();
    Compose::forRows(h, kMinRows, [&](int y0, int y1) {
        std::vector<float> acc(size_t(w) * 4); // one row, premultiplied
        for (int y = y0; y < y1; ++y) {
            std::fill(acc.begin(), acc.end(), 0.0f);
            auto lay = [&](const uint8_t* row, int x0, int x1, int dx, float alpha, float t, int how) {
                for (int x = x0; x < x1; ++x) {
                    const uint8_t* s = row + size_t(x - dx) * 4;
                    if (!s[3]) continue;
                    const float a = s[3] / 255.0f * alpha;
                    float c[3];
                    for (int i = 0; i < 3; ++i) c[i] = (s[i] / 255.0f * (1 - t) + tint[i] * t) * a;
                    float* p = acc.data() + size_t(x) * 4;
                    if (how == 1) { // add
                        for (int i = 0; i < 3; ++i) p[i] += c[i];
                    } else if (how == 2) { // screen
                        for (int i = 0; i < 3; ++i) p[i] = c[i] + p[i] - c[i] * p[i];
                    } else {
                        for (int i = 0; i < 3; ++i) p[i] = c[i] + p[i] * (1 - a);
                    }
                    p[3] = a + p[3] * (1 - a);
                }
            };
            for (const Copy& c : copies) {
                const int sy0 = y - c.dy;
                if (sy0 < 0 || sy0 >= h) continue;
                const QRect area = c.pic->contentArea();
                if (sy0 < area.top() || sy0 > area.bottom()) continue;
                const int x0 = std::max(0, area.left() + c.dx), x1 = std::min(w, area.right() + 1 + c.dx);
                if (x0 >= x1) continue;
                lay(c.pic->data() + size_t(sy0) * w * 4, x0, x1, c.dx, c.alpha, c.tint, mode);
            }
            if (!echoesOnly) {
                const QRect area = src->contentArea();
                if (y >= area.top() && y <= area.bottom())
                    lay(src->data() + size_t(y) * w * 4, std::max(0, area.left()), std::min(w, area.right() + 1), 0,
                        1.0f, 0.0f, 0);
            }
            uint8_t* o = d + size_t(y) * w * 4;
            for (int x = 0; x < w; ++x, o += 4) {
                const float* p = acc.data() + size_t(x) * 4;
                const float a = std::min(1.0f, p[3]);
                if (a <= 0) {
                    o[0] = o[1] = o[2] = o[3] = 0;
                    continue;
                }
                for (int i = 0; i < 3; ++i) o[i] = uint8_t(std::lround(std::clamp(p[i] / a, 0.0f, 1.0f) * 255.0f));
                o[3] = uint8_t(std::lround(a * 255.0f));
            }
        }
    });
    *out = std::move(b);
    return true;
}

} // namespace

void registerEchoNodes(QVector<NodeType>& out)
{
    NodeType echo;
    echo.id = QStringLiteral("echo");
    echo.name = T("Echo");
    echo.description = T("Verzögerte, verblassende Kopien des Eingangs ziehen hinterher (Zeit-Echo, Geisterspur, "
                         "Echo-Klone einer freigestellten Person). Verzögerung je Kopie in Sekunden (ganze Bilder), jede Kopie "
                         "um Abnahme schwächer, Tönung am stärksten bei der ältesten; das aktuelle Bild liegt oben. "
                         "Vor dem Clip-Anfang gibt es keine Kopie. Anzahl 0 = aus");
    echo.inputs = {QStringLiteral("src")};
    EffectParam tint;
    tint.key = QStringLiteral("tint");
    tint.label = T("Tönung");
    tint.type = EffectParam::Color;
    tint.defaultValue = QColor(64, 160, 255).name(QColor::HexArgb);
    EffectParam mode;
    mode.key = QStringLiteral("mode");
    mode.label = T("Modus");
    mode.type = EffectParam::Choice;
    mode.defaultValue = QStringLiteral("normal");
    mode.choices = {QStringLiteral("normal"), QStringLiteral("add"), QStringLiteral("screen")};
    mode.choiceLabels = {T("Normal"), T("Addieren"), T("Aufhellen")};
    EffectParam output;
    output.key = QStringLiteral("output");
    output.label = T("Ausgabe");
    output.type = EffectParam::Choice;
    output.defaultValue = QStringLiteral("picture");
    output.choices = {QStringLiteral("picture"), QStringLiteral("echoes")};
    output.choiceLabels = {T("Bild mit Echos"), T("Nur Echos")};
    echo.params = {num("count", N_("Anzahl"), 3, 0, kMaxCount, 1, 0),
                   num("delay", N_("Verzögerung"), 0.1, 0.01, 2, 0.01, 2),
                   num("opacity", N_("Deckkraft"), 0.6, 0, 1, 0.01, 2),
                   num("falloff", N_("Abnahme"), 0.6, 0, 1, 0.01, 2),
                   mode,
                   tint,
                   num("tint_amount", N_("Tönungsstärke"), 0, 0, 1, 0.01, 2),
                   num("shift_x", N_("Versatz X"), 0, -1000, 1000, 0.5, 1),
                   num("shift_y", N_("Versatz Y"), 0, -1000, 1000, 0.5, 1),
                   output};
    echo.pastInput = QStringLiteral("src");
    // Changes with time while it has copies (also for a still input: no copies before the clip's start)
    echo.isVarying = [](const NodeType& k, const QVariantMap& v) { return std::lround(numValue(k, v, "count")) > 0; };
    echo.eval = evalEcho;
    out << echo;
}

} // namespace Picture::Comp
