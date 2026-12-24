// SPDX-License-Identifier: AGPL-3.0-only
// Code clips (0.30, engine/picture/CodeScene.h): the Canvas commands at known pixels, the same picture whether sought
// or played and from several threads, nothing kept between pictures, seeded randomness, the time limit (endless loops,
// also in try/catch and in a sort), size limits, error lines, untrusted scripts not run (placeholder), project file
// (format 10 only when used, pictures relative), split clips, undo, and the scenes of guide topic 'code'.
// Synthetic pictures only. SCHNEIDI_PICTURE_DUMP=<folder>: saves the scenes there to look at.
#include "render_check.h"

#include "core/CodeClip.h"
#include "core/CodeTrust.h"
#include "core/Editor.h"
#include "core/ExportCheck.h"
#include "core/PathKey.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/ProjectRefs.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"
#include "engine/RenderCache.h"
#include "engine/picture/CodeScene.h"
#include "core/CompGraph.h"
#include "core/EffectRegistry.h"

#include <QApplication>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPainter>
#include <QRegularExpression>
#include <QSettings>
#include <QTemporaryDir>
#include <QUndoStack>

#include <atomic>
#include <chrono>
#include <thread>

using namespace Picture;

namespace {

const ProjectFormat kFormat{320, 180, {25, 1}};

CodeStyle style(const QString& source)
{
    CodeStyle c;
    c.source = source;
    return c;
}
// The body of draw()
QString body(const QString& commands) { return "function draw(ctx, t, w, h, input) {\n" + commands + "\n}"; }

struct Drawn {
    QImage image;
    CodeScene::Outcome outcome;
};
Drawn drawn(const CodeStyle& c, double t = 0, const CodeScene::Images& images = {}, double scale = 1)
{
    Drawn d;
    d.image = QImage(int(320 * scale), int(180 * scale), QImage::Format_ARGB32_Premultiplied);
    d.image.fill(Qt::transparent);
    QPainter p(&d.image);
    p.scale(scale, scale);
    d.outcome = CodeScene::draw(p, c, {t, 4, 25, QSizeF(320, 180)}, images);
    return d;
}

bool at(const QImage& img, int x, int y, const QColor& c, int tol = 6)
{
    const QColor p = img.pixelColor(x, y);
    const bool ok = std::abs(p.red() - c.red()) <= tol && std::abs(p.green() - c.green()) <= tol
                    && std::abs(p.blue() - c.blue()) <= tol && std::abs(p.alpha() - c.alpha()) <= tol;
    if (!ok) std::printf("       pixel %d,%d = %s, expected %s\n", x, y, qPrintable(p.name(QColor::HexArgb)), qPrintable(c.name(QColor::HexArgb)));
    return ok;
}
const QColor kRed(255, 0, 0), kBlue(0, 0, 255), kLime(0, 255, 0), kNone(0, 0, 0, 0);

bool draws(const QString& commands, const std::function<bool(const QImage&)>& test)
{
    const Drawn d = drawn(style(body(commands)));
    if (!d.outcome.ok) std::printf("       %s\n", qPrintable(d.outcome.text()));
    return d.outcome.ok && test(d.image);
}

void testCommands()
{
    CHECK(draws("ctx.fillStyle='#f00'; ctx.fillRect(10, 10, 50, 50)",
                [](const QImage& i) { return at(i, 30, 30, kRed) && at(i, 70, 30, kNone); }));
    // The size drawn does not matter: w and h stay the project's
    const Drawn half = drawn(style(body("ctx.fillStyle='blue'; ctx.fillRect(w/2, 0, w/2, h)")), 0, {}, 0.5);
    CHECK(half.outcome.ok && at(half.image, 100, 40, kBlue) && at(half.image, 60, 40, kNone));
    // CSS puts the opacity last
    CHECK(draws("ctx.fillStyle='#ff000080'; ctx.fillRect(0, 0, 50, 50)", [](const QImage& i) { return at(i, 20, 20, QColor(255, 0, 0, 128)); }));
    CHECK(draws("ctx.fillStyle='rgba(0,255,0,0.5)'; ctx.globalAlpha=0.5; ctx.fillRect(0,0,50,50)",
                [](const QImage& i) { return at(i, 20, 20, QColor(0, 255, 0, 64)); }));
    CHECK(draws("ctx.fillStyle='hsl(240, 100%, 50%)'; ctx.fillRect(0,0,50,50)", [](const QImage& i) { return at(i, 20, 20, kBlue); }));
    // Paths: arc, a part of one, rounded rectangle, bezier, holes
    CHECK(draws("ctx.fillStyle='red'; ctx.beginPath(); ctx.arc(100, 90, 40, 0, Math.PI*2); ctx.fill()",
                [](const QImage& i) { return at(i, 100, 90, kRed) && at(i, 136, 90, kRed) && at(i, 132, 122, kNone); }));
    CHECK(draws("ctx.fillStyle='red'; ctx.beginPath(); ctx.moveTo(100,90); ctx.arc(100, 90, 40, 0, Math.PI/2); ctx.fill()", // y down: the lower right
                [](const QImage& i) { return at(i, 115, 105, kRed) && at(i, 115, 75, kNone) && at(i, 85, 105, kNone); }));
    CHECK(draws("ctx.fillStyle='red'; ctx.beginPath(); ctx.arc(100, 90, 40, 0, Math.PI/2, true); ctx.lineTo(100,90); ctx.fill()",
                [](const QImage& i) { return at(i, 85, 75, kRed) && at(i, 115, 105, kNone); }));
    CHECK(draws("ctx.fillStyle='red'; ctx.beginPath(); ctx.roundRect(20,20,100,60,[30,0,0,0]); ctx.fill()",
                [](const QImage& i) { return at(i, 23, 23, kNone) && at(i, 118, 21, kRed) && at(i, 118, 78, kRed) && at(i, 21, 78, kRed); }));
    CHECK(draws("ctx.fillStyle='red'; ctx.beginPath(); ctx.rect(0,0,100,100); ctx.rect(30,30,40,40); ctx.fill('evenodd')",
                [](const QImage& i) { return at(i, 10, 10, kRed) && at(i, 50, 50, kNone); }));
    // Transforms and save/restore; a path keeps its place when the transform changes after it
    CHECK(draws("ctx.fillStyle='red'; ctx.save(); ctx.translate(100,50); ctx.scale(2,2); ctx.fillStyle='blue'; ctx.fillRect(0,0,10,10);"
                "ctx.restore(); ctx.fillRect(0,0,10,10)",
                [](const QImage& i) { return at(i, 115, 65, kBlue) && at(i, 125, 65, kNone) && at(i, 5, 5, kRed); }));
    CHECK(draws("ctx.fillStyle='red'; ctx.save(); ctx.translate(100,50); ctx.beginPath(); ctx.rect(0,0,20,20); ctx.restore(); ctx.fill()",
                [](const QImage& i) { return at(i, 110, 60, kRed) && at(i, 10, 10, kNone); }));
    // A transform scaled to nothing draws nothing and does no harm
    CHECK(draws("ctx.fillStyle='red'; ctx.save(); ctx.scale(0,0); ctx.beginPath(); ctx.rect(0,0,99,99); ctx.fill(); ctx.fillText('x',0,0); ctx.restore();"
                "ctx.fillRect(0,0,10,10)", [](const QImage& i) { return at(i, 5, 5, kRed) && at(i, 50, 50, kNone); }));
    // Clip until restore
    CHECK(draws("ctx.fillStyle='red'; ctx.save(); ctx.beginPath(); ctx.rect(0,0,50,50); ctx.clip(); ctx.fillRect(0,0,100,100); ctx.restore();"
                "ctx.fillStyle='blue'; ctx.fillRect(100,0,50,50)",
                [](const QImage& i) { return at(i, 25, 25, kRed) && at(i, 75, 75, kNone) && at(i, 120, 20, kBlue); }));
    // Gradients
    CHECK(draws("const g=ctx.createLinearGradient(0,0,320,0); g.addColorStop(0,'#f00'); g.addColorStop(1,'#00f'); ctx.fillStyle=g; ctx.fillRect(0,0,320,180)",
                [](const QImage& i) { return at(i, 2, 90, kRed) && at(i, 317, 90, kBlue) && at(i, 160, 90, QColor(127, 0, 128)); }));
    CHECK(draws("const g=ctx.createRadialGradient(160,90,0,160,90,80); g.addColorStop(0,'#f00'); g.addColorStop(1,'#00f'); ctx.fillStyle=g; ctx.fillRect(0,0,320,180)",
                [](const QImage& i) { return at(i, 160, 90, kRed, 10) && at(i, 10, 90, kBlue); }));
    // Modes
    CHECK(draws("ctx.fillStyle='red'; ctx.fillRect(0,0,100,100); ctx.globalCompositeOperation='destination-out'; ctx.fillRect(20,20,20,20)",
                [](const QImage& i) { return at(i, 30, 30, kNone) && at(i, 60, 60, kRed); }));
    CHECK(draws("ctx.fillStyle='#f00'; ctx.fillRect(0,0,100,100); ctx.globalCompositeOperation='lighter'; ctx.fillStyle='#0f0'; ctx.fillRect(0,0,50,50)",
                [](const QImage& i) { return at(i, 30, 30, QColor(255, 255, 0)); }));
    CHECK(draws("ctx.fillStyle='red'; ctx.fillRect(0,0,100,100); ctx.clearRect(10,10,20,20)", [](const QImage& i) { return at(i, 20, 20, kNone); }));
    // Lines and dashes
    CHECK(draws("ctx.strokeStyle='red'; ctx.lineWidth=10; ctx.setLineDash([20,20]); ctx.beginPath(); ctx.moveTo(0,50); ctx.lineTo(200,50); ctx.stroke()",
                [](const QImage& i) { return at(i, 10, 50, kRed) && at(i, 30, 50, kNone) && at(i, 50, 50, kRed); }));
    // Text: aligned, measured, the same width however large it is drawn
    CHECK(draws("ctx.font='800 60px sans-serif'; ctx.textAlign='center'; ctx.textBaseline='middle'; ctx.fillStyle='red'; ctx.fillText('HHH', 160, 90);"
                "const m=ctx.measureText('HHH').width; if (!(m > 80 && m < 200)) throw new Error('width '+m);"
                "ctx.font='800 6px sans-serif'; const n=ctx.measureText('HHH').width; if (Math.abs(n*10-m) > 0.01) throw new Error('scaled '+n)",
                [](const QImage& i) {
                    int left = 320, right = 0, top = 180, bottom = 0;
                    for (int y = 0; y < 180; ++y)
                        for (int x = 0; x < 320; ++x)
                            if (qAlpha(i.pixel(x, y)) > 100) left = std::min(left, x), right = std::max(right, x), top = std::min(top, y), bottom = std::max(bottom, y);
                    return std::abs((left + right) / 2 - 160) <= 3 && std::abs((top + bottom) / 2 - 90) <= 2 && bottom - top > 30;
                }));
    // A glow: the shadow spreads round the shape, in its colour
    CHECK(draws("ctx.shadowColor='#00f'; ctx.shadowBlur=30; ctx.fillStyle='red'; ctx.fillRect(100,60,60,60)", [](const QImage& i) {
        const QColor near = i.pixelColor(92, 90), far = i.pixelColor(20, 90);
        return at(i, 130, 90, kRed) && near.blue() > 200 && near.alpha() > 40 && near.alpha() < 200 && far.alpha() == 0;
    }));
    CHECK(draws("ctx.shadowColor='#00f'; ctx.shadowOffsetX=40; ctx.fillStyle='red'; ctx.fillRect(20,20,30,30)",
                [](const QImage& i) { return at(i, 35, 35, kRed) && at(i, 75, 35, kBlue); }));
    // Pictures by name, only those given
    QImage logo(100, 50, QImage::Format_RGB32);
    logo.fill(QColor(0, 255, 0));
    const Drawn pic = drawn(style(body("const s=ctx.imageSize('logo'); ctx.drawImage('logo', 10, 10, s.width/2, s.height/2)")), 0, {{"logo", logo}});
    CHECK(pic.outcome.ok && at(pic.image, 30, 20, kLime) && at(pic.image, 70, 20, kNone));
    const Drawn missing = drawn(style(body("ctx.drawImage('/etc/hostname', 0, 0)")), 0, {{"logo", logo}});
    CHECK(!missing.outcome.ok && missing.outcome.error.contains("only: logo") && missing.outcome.line == 2);
}

// Seeking = playing = several threads; nothing a script leaves behind reaches the next picture
void testDeterminism()
{
    const CodeStyle c = style("let calls = 0; const list = [];\n" + body(
        "calls++; list.push(calls); if (calls !== 1 || list.length !== 1) throw new Error('state kept: ' + calls);\n"
        "for (let i = 0; i < 40; i++) { ctx.fillStyle = `hsl(${Math.random()*360}, 80%, 50%)`;\n"
        "ctx.beginPath(); ctx.arc(random()*w, h/2 + noise(i, t)*60, 4 + 10*random(i), 0, 7); ctx.fill(); }\n"
        "ctx.fillStyle='#fff'; ctx.font='30px sans-serif'; ctx.fillText(t.toFixed(2), 10, 40);"));
    std::vector<QImage> played;
    for (int i = 0; i < 50; ++i) {
        const Drawn d = drawn(c, i / 25.0);
        if (!CHECK(d.outcome.ok)) std::printf("       %s\n", qPrintable(d.outcome.text()));
        played.push_back(d.image);
    }
    CHECK(played[3] != played[4]);
    for (int i : {41, 3, 17, 0, 49, 3}) CHECK(drawn(c, i / 25.0).image == played[size_t(i)]);
    std::atomic<int> wrong{0};
    std::vector<std::thread> threads;
    for (int k = 0; k < 3; ++k)
        threads.emplace_back([&, k] {
            for (int i = 0; i < 50; ++i) {
                const int frame = k == 0 ? i : k == 1 ? 49 - i : (i * 7) % 50;
                if (drawn(c, frame / 25.0).image != played[size_t(frame)]) ++wrong;
            }
        });
    for (std::thread& t : threads) t.join();
    CHECK_EQ(wrong.load(), 0);
    CodeStyle other = c;
    other.seed = 2;
    CHECK(drawn(other, 0).image != played[0]);
    // Ways to keep something for the next picture: refused, or gone in it (found = what the next picture looks for)
    const QPair<const char*, const char*> keeps[] = {
        {"Math.kept = 1", "Math.kept"}, {"Array.prototype.kept = 1", "[].kept"},
        {"Array.prototype.push(1)", "Array.prototype.length"}, {"Array.prototype.push(1)", "[][0]"},
        {"Array.prototype[0] = 1", "[][0]"}, {"Array.prototype.unshift(1)", "[][0]"}, {"Array.prototype.splice(0, 0, 1)", "[][0]"}, {"Array.prototype.fill.call(Array.prototype, 1)", "[][0]"},
        {"((s) => { if (s.length > 1) throw new Error('kept'); s.push(1); })`a`", "false"}, {"kept = 1", "typeof kept !== 'undefined'"},
        {"ctx.kept = 1", "ctx.kept"}, {"random.kept = 1", "random.kept"}, {"ease.out.kept = 1", "ease.out.kept"},
        {"Math.random.kept = 1", "Math.random.kept"}, {"Math.random.prototype.kept = 1", "(Math.random.prototype || {}).kept"},
        {"[].map.kept = 1", "[].map.kept"}, {"''.replace.kept = 1", "''.replace.kept"}, {"Object.keys.kept = 1", "Object.keys.kept"},
        {"JSON.stringify.kept = 1", "JSON.stringify.kept"}, {"ctx.fillRect.kept = 1", "ctx.fillRect.kept"},
        {"Object.getPrototypeOf(ctx).kept = 1", "ctx.kept"},
        {"Object.getPrototypeOf(ctx.createLinearGradient(0,0,1,1)).kept = 1", "ctx.createLinearGradient(0,0,1,1).kept"},
        {"Object.getPrototypeOf([][Symbol.iterator]()).kept = 1", "[][Symbol.iterator]().kept"},
        {"Object.getPrototypeOf(function* () {}).kept = 1", "(function* () {}).kept"},
        {"Object.getOwnPropertyDescriptor(Map.prototype, 'size').get.kept = 1", "Object.getOwnPropertyDescriptor(Map.prototype, 'size').get.kept"},
        {"/(ab)/.test('ab')", "RegExp.$1 || RegExp.lastMatch"},
        {"Function('return this')().kept = 1", "Function('return this')().kept"}};
    for (const auto& [keep, found] : keeps) {
        drawn(style(body(keep)));
        const Drawn d = drawn(style(body(QString("if (%1) throw new Error('kept')").arg(found))));
        if (!CHECK(d.outcome.ok || !d.outcome.error.contains("kept"))) std::printf("       %s\n", keep);
    }
    CHECK(drawn(style(body("if (ctx.fillStyle !== '#000000') throw new Error('left over'); ctx.fillStyle='red'"))).outcome.ok);
    CHECK(drawn(style(body("if (ctx.fillStyle !== '#000000') throw new Error('left over'); ctx.fillStyle='red'"))).outcome.ok);
    // No clock, no file, no network
    for (const char* name : {"Date", "XMLHttpRequest", "fetch", "require", "Qt", "setTimeout", "ArrayBuffer", "Promise"})
        CHECK(drawn(style(body(QString("if (typeof %1 !== 'undefined') throw new Error('there')").arg(name)))).outcome.ok);
    // The same text on every computer
    CHECK(drawn(style(body("const s = (1234567.5).toLocaleString(); if (s !== '1,234,567.5') throw new Error(s)"))).outcome.ok);
    CHECK(drawn(style(body("const a=[1,[2,[3]]].flat(); if (a.length!==3 || a.at(-2)!==2 || 'a-b-c'.replaceAll('-','')!=='abc' || Object.fromEntries([['x',4]]).x!==4) throw new Error('x')"))).outcome.ok);
}

// A script reaches drawing commands and nothing of the program behind them: everything reachable from ctx, a gradient and
// what the commands return is listed, less what the language itself has
void testFacade()
{
    QImage logo(10, 10, QImage::Format_RGB32);
    logo.fill(Qt::green);
    const char* walk = R"JS(
  const seen = new Set(), extra = [];
  const allowed = new Set(("fillStyle strokeStyle lineWidth lineCap lineJoin miterLimit lineDashOffset globalAlpha globalCompositeOperation " +
    "font textAlign textBaseline letterSpacing shadowBlur shadowColor shadowOffsetX shadowOffsetY save restore translate rotate scale " +
    "transform setTransform resetTransform beginPath closePath moveTo lineTo bezierCurveTo quadraticCurveTo arc ellipse arcTo rect " +
    "roundRect fill stroke clip fillRect strokeRect clearRect setLineDash getLineDash fillText strokeText measureText " +
    "createLinearGradient createRadialGradient createConicGradient drawImage imageSize addColorStop " +
    "width height actualBoundingBoxAscent actualBoundingBoxDescent fontBoundingBoxAscent fontBoundingBoxDescent").split(" "));
  const walk = (first, path, note) => {
    const open = [[first, path]];
    while (open.length > 0) {
      const [o, where] = open.pop();
      if (o === null || (typeof o !== "object" && typeof o !== "function") || seen.has(o)) continue;
      seen.add(o);
      open.push([Object.getPrototypeOf(o), where + ".__proto__"]);
      const names = Object.getOwnPropertyNames(o).concat(Object.getOwnPropertySymbols(o));
      for (const k in o) if (names.indexOf(k) < 0) names.push(k); // what an object of the program answers to
      for (const k of names) {
        const plain = typeof o === "function" && ["name", "length", "prototype"].indexOf(k) >= 0 || k === "constructor";
        if (note && !plain && !allowed.has(k) && k !== Symbol.toStringTag && String(k) !== "Symbol(number)" && !(Array.isArray(o) && (k === "length" || k >= 0)))
          extra.push(where + "." + String(k));
        const d = Object.getOwnPropertyDescriptor(o, k) || {value: o[k]};
        open.push([d.value, where + "." + String(k)], [d.get, where + ".get " + String(k)], [d.set, where + ".set " + String(k)]);
      }
    }
  };
  walk(Function("return this")(), "", false);
  const g = ctx.createLinearGradient(0, 0, 1, 1), r = ctx.createRadialGradient(0, 0, 0, 0, 0, 1), c = ctx.createConicGradient(0, 0, 0);
  ctx.fillStyle = g; ctx.strokeStyle = r; ctx.setLineDash([1, 2]); ctx.letterSpacing = "2px";
  if (ctx.fillStyle !== g || ctx.strokeStyle !== r) throw new Error("another gradient comes back");
  const things = {ctx: ctx, g: g, r: r, c: c, fill: ctx.fillStyle, text: ctx.measureText("x"), size: ctx.imageSize("logo"), dash: ctx.getLineDash()};
  for (const name in things) walk(things[name], name, true);
  for (const name in things)
    for (const o of [things[name], things[name].fillRect || {}, things[name].addColorStop || {}])
      for (const k of ["objectName", "objectNameChanged", "destroyed", "deleteLater", "connect", "disconnect"])
        if (k in o) extra.push(name + " has " + k);
  if (extra.length > 0) throw new Error("reachable: " + extra.join(" "));
)JS";
    const Drawn d = drawn(style(body(walk)), 0, {{"logo", logo}});
    if (!CHECK(d.outcome.ok)) std::printf("       %s\n", qPrintable(d.outcome.text()));
    // A signal of the object behind ctx called the script back before the next picture, where no time limit ran
    CodeScene::setTimeLimit(200);
    const CodeStyle hook = style(body("try { ctx.objectName = 'x' + t; ctx.objectNameChanged.connect(() => { while (true) {} }); } catch (e) {}"));
    drawn(hook, 0);
    QElapsedTimer clock;
    clock.start();
    drawn(hook, 1);
    CHECK(clock.elapsed() < 1500);
    CodeScene::setTimeLimit(2000);
    // Many gradients, collected as garbage in between (Qt's own weak table crashed there)
    CHECK(drawn(style(body("for (let i = 0; i < 20000; i++) { const g = ctx.createLinearGradient(0,0,i,1); g.addColorStop(0,'red'); ctx.fillStyle = g; const junk = [i, {}]; }"
                           "ctx.fillRect(0,0,9,9)"))).outcome.ok);
    // A made-up number is no way to anything
    CHECK(drawn(style(body("const g = ctx.createLinearGradient(0,0,1,1), k = Object.getOwnPropertySymbols(g)[0];\n"
                           "for (const n of [-5, 7, 1e9, NaN]) { let ok = false; try { ctx.fillStyle = {[k]: n}; ok = isNaN(n); } catch (e) { ok = true; } if (!ok) throw new Error('taken: ' + n); }"))).outcome.ok);
    // A gradient made with what is none, a stop at no place
    CHECK(!drawn(style(body("ctx.fillStyle = {addColorStop: 1}"))).outcome.ok);
    CHECK(!drawn(style(body("ctx.createLinearGradient(0,0,1,1).addColorStop(2, 'red')"))).outcome.ok);
    CHECK(!drawn(style(body("for (;;) ctx.createLinearGradient(0,0,1,1)"))).outcome.ok);
}

void testLimits()
{
    CodeScene::setTimeLimit(200);
    for (const char* loop : {"while (true) {}", "for (;;) { try { while (true) {} } catch (e) {} }", "[3,1,2].sort(() => { for (;;) {} })",
                             "function f() { try { for (;;) {} } finally { f(); } } f()"}) {
        QElapsedTimer clock;
        clock.start();
        const Drawn d = drawn(style(body(loop)));
        CHECK(!d.outcome.ok && d.outcome.timeout);
        if (!CHECK(clock.elapsed() < 2000)) std::printf("       %s took %lld ms\n", loop, clock.elapsed());
    }
    // The op's trial run gives the first picture a second try (a busy machine at the program's start), then says so
    QElapsedTimer trial;
    trial.start();
    CHECK(CodeScene::check(style(body("while (true) {}")), kFormat, 0, 1, {}).outcome.timeout);
    CHECK(trial.elapsed() >= 390 && trial.elapsed() < 2000);
    const Drawn top = drawn(style("while (true) {}\n" + body("")));
    CHECK(!top.outcome.ok && top.outcome.timeout);
    CHECK(drawn(style(body("ctx.fillRect(0,0,9,9)"))).outcome.ok); // the thread draws on
    // paint(): stopped twice, then not run again until retry()
    const CodeStyle endless = style(body("while (true) {} // endless"));
    CodeTrust::trustScript(endless.source);
    std::vector<uint8_t> px(320 * 180 * 4);
    const auto paint = [&] {
        QElapsedTimer clock;
        clock.start();
        CodeScene::paint(px.data(), 320, 180, {}, QSize(320, 180), endless, {0, 4, 25, QSizeF(320, 180)}, {});
        return clock.elapsed();
    };
    for (int i = 0; i < CodeScene::kStrikes; ++i) CHECK(paint() >= 190);
    CHECK(paint() < 150);
    CHECK(CodeScene::lastError(0, endless).timeout);
    CodeScene::retry(0);
    CHECK(paint() >= 190);
    CodeScene::setTimeLimit(2000);
    // What runs inside the engine cannot be stopped: too large is refused at once
    for (const char* huge : {"Array(3e8).fill(0)", "'x'.repeat(5e8)", "const a = []; a.length = 4e9; a.join()", "Array.from({length: 3e8})",
                             "''.padStart(1e9)", "[].constructor(3e8).fill(1)"}) {
        QElapsedTimer clock;
        clock.start();
        const Drawn d = drawn(style(body(huge)));
        if (!CHECK(!d.outcome.ok && clock.elapsed() < 500)) std::printf("       %s: %s, %lld ms\n", huge, qPrintable(d.outcome.text()), clock.elapsed());
    }
    CHECK(!drawn(style(body("function f() { f(); } f()"))).outcome.ok);
    CHECK(!drawn(style(body("for (;;) ctx.save()"))).outcome.ok);
}

void testErrors()
{
    const auto line = [](const QString& source) {
        const Drawn d = drawn(style(source));
        if (d.outcome.ok) std::printf("       no error: %s\n", qPrintable(source.left(80)));
        else if (d.outcome.line == 0) std::printf("       %s\n", qPrintable(d.outcome.error));
        return d.outcome.ok ? -1 : d.outcome.line;
    };
    CHECK_EQ(line("function draw(ctx) {\n  let a = ;\n}"), 2);
    CHECK_EQ(line("function draw(ctx) {\n\n  foo.bar();\n}"), 3);
    CHECK_EQ(line("// one\n// two\nconst x = nope;\nfunction draw() {}"), 3);
    CHECK_EQ(line("function draw(ctx) {\n  ctx.fillStyle = 'blurple';\n}"), 2);
    CHECK_EQ(line("function draw(ctx) {\n  ctx.lineWdth = 3;\n}"), 2); // a typo is not swallowed
    CHECK_EQ(line("function draw(ctx) {\n  ctx.fillRect(1);\n}"), 2);
    CHECK_EQ(line("function help(ctx) {\n  ctx.nope();\n}\nfunction draw(ctx) {\n  help(ctx);\n}"), 2);
    CHECK_EQ(line("function draw(ctx) {\n  const a = 1;\n  function f() { return f() + 1; }\n  f();\n}"), 3);
    CHECK_EQ(line("function draw(ctx) {\n  Array(3e8);\n}"), 2); // raised in a helper: the script's line
    CHECK(line("function draw(ctx) {\n  throw 'just text';\n}") >= 0);
    CHECK_EQ(line("function paint(ctx) {}"), 0);
    CHECK(drawn(style("function paint(ctx) {}")).outcome.error.contains("no function draw"));
    CHECK(!drawn(style("})(); (function(){")).outcome.ok);
    // No address of an object in a message (differs from run to run)
    CHECK(!drawn(style(body("ctx.nope()"))).outcome.error.contains("0x"));
    // Parameters
    CodeScene::Outcome o;
    const QVector<CodeScene::Param> ps =
        CodeScene::params("const params = {title: 'Hi', n: {type:'number', default: 3, min: 1, max: 5, label: 'Count'}, tint: '#fc0', on: true};\n" + body(""), &o);
    CHECK(o.ok);
    if (CHECK_EQ(ps.size(), 4)) {
        CHECK(ps[0].name == "title" && ps[0].type == "text" && ps[1].type == "number" && ps[1].max == 5 && ps[1].label == "Count"
              && ps[2].type == "color" && ps[3].type == "bool");
    }
    CodeStyle v = style("const params = {n: {type:'number', default: 3, min: 1, max: 5}, tint: '#f00'};\n"
                        + body("ctx.fillStyle = input.tint; ctx.fillRect(0, 0, input.n * 10, 10)"));
    CHECK(at(drawn(v).image, 25, 5, kRed) && at(drawn(v).image, 35, 5, kNone));
    v.values = {{"n", 99}, {"tint", "#0000ff"}};
    CHECK(at(drawn(v).image, 45, 5, kBlue) && at(drawn(v).image, 55, 5, kNone)); // clamped to max
    v.values = {{"n", "junk"}, {"tint", "junk"}};
    CHECK(at(drawn(v).image, 25, 5, kRed));
    CHECK(!drawn(style("const params = {fps: 3};\n" + body(""))).outcome.ok);
}

// The time limit holds wherever a script can run: getters of params, the text of a thrown error
void testWatchdog()
{
    CodeScene::setTimeLimit(200);
    for (const QString& source : {"const params = {get x() { while (true) {} }};\n" + body(""),
                                  "const params = {x: {type: 'text', get default() { while (true) {} }}};\n" + body(""),
                                  "const params = {x: {toString() { while (true) {} }}};\n" + body(""),
                                  body("const e = new Error('x'); e.toString = () => { while (true) {} }; throw e"),
                                  body("const e = new Error('x'); Object.defineProperty(e, 'stack', {get() { while (true) {} }}); throw e"),
                                  body("throw {toString() { while (true) {} }}")}) {
        QElapsedTimer clock;
        clock.start();
        const Drawn d = drawn(style(source));
        if (!CHECK(!d.outcome.ok && clock.elapsed() < 1500)) std::printf("       %s\n", qPrintable(source.left(70)));
        CHECK(drawn(style(body("ctx.fillRect(0,0,9,9)"))).outcome.ok);
    }
    CodeScene::setTimeLimit(2000);
}

// What native functions put together is limited too, not only what goes in
void testOutputLimits()
{
    for (const char* huge : {"Array(2000).fill('a'.repeat(1000)).join('')", "String(Array(2000).fill('a'.repeat(1000)))",
                             "[1,2,3].join('a'.repeat(900000))", "'a'.repeat(3000).replace(/a/g, 'b'.repeat(1000))",
                             "'a'.repeat(3000).replace(/a/g, () => 'b'.repeat(1000))", "'a'.repeat(3000).replace(/a+/, '$&'.repeat(1000))",
                             "'a'.repeat(3000).replaceAll('a', 'b'.repeat(1000))", "''.concat('a'.repeat(600000), 'a'.repeat(600000))",
                             "JSON.stringify(Array(2000).fill('a'.repeat(1000)))", "const a = Array(600000).fill(0); a.concat(a)",
                             "/a/g[Symbol.replace]('a'.repeat(2000), 'b'.repeat(1000))",
                             "JSON.stringify(Array(10).fill(new String('x'.repeat(200000))))",
                             "Math.max.apply(null, {length: 4e9})", "Reflect.apply(Math.max, null, {length: 4e9})"}) {
        QElapsedTimer clock;
        clock.start();
        const Drawn d = drawn(style(body(huge)));
        if (!CHECK(!d.outcome.ok && clock.elapsed() < 1000)) std::printf("       %s: %s\n", huge, qPrintable(d.outcome.text()));
    }
    // and small ones work as everywhere
    const Drawn d = drawn(style(body(
        "const eq = (a, b) => { if (a !== b) throw new Error(a + ' / ' + b); };\n"
        "eq([1, null, [2, 3]].join('-'), '1--2,3'); eq([1, 2].join(), '1,2'); eq('a.b'.replace('.', '$&$&'), 'a..b');\n"
        "eq('John Smith'.replace(/(\\w+) (\\w+)/, '$2 $1'), 'Smith John'); eq('aXbX'.replace(/x/gi, (m, i) => m + i), 'aX1bX3');\n"
        "eq('a'.concat('b', 1), 'ab1'); eq(JSON.stringify({a: [1, 'x'], b: undefined}), '{\"a\":[1,\"x\"]}');\n"
        "eq(JSON.stringify({a: 1, b: 2}, ['a']), '{\"a\":1}'); eq(JSON.stringify([1], null, 1), '[\\n 1\\n]'); eq(JSON.stringify(undefined), undefined);\n"
        "eq('a'.repeat(600000).replace(/a+/, 'b'.repeat(600000)).length, 600000); eq('a'.repeat(600000).replace(/a+/, () => 'b'.repeat(600000)).length, 600000);\n"
        "eq('a'.repeat(600000).replace(/a+/, '$&').length, 600000); eq('abab'.replace('b', 'x'), 'axab'); eq('ab'.replace('c', 'x'), 'ab');\n"
        "eq('aab'.replace(/a/y, 'x'), 'xab'); eq('abc'.replace(/b/g, 'x'), 'axc');\n"
        "eq([1].concat([2], 3).length, 3); eq(Math.max.apply(null, [1, 5]), 5); eq(Math.max.apply(null), -Infinity); eq('a-b'.replaceAll('-', '$'), 'a$b');")));
    if (!CHECK(d.outcome.ok)) std::printf("       %s\n", qPrintable(d.outcome.text()));
}

Clip codeClip(int id, const QString& source, int length = 50)
{
    Clip c;
    c.id = id;
    c.kind = ClipKind::Title;
    c.title.kind = TitleKind::Code;
    c.title.text.clear();
    c.title.code.source = source;
    c.out = length - 1;
    return c;
}
Timeline timelineOf(QVector<Clip> clips)
{
    Timeline tl = emptyTimeline();
    TimelineOps::ensureTracks(tl, TrackKind::Video, 1);
    tl.video[0].clips = std::move(clips);
    return tl;
}

// In the renderer: a clip like any other; an untrusted or failing one shows a placeholder
void testRender()
{
    const QString source = body("ctx.fillStyle = '#ff0000'; ctx.fillRect(0, 0, w * t / 2, h); if (t > 1.5) nope();");
    CodeTrust::resetForTests();
    const Timeline tl = timelineOf({codeClip(1, source)});
    const QImage held = Check::renderFrame(tl, kFormat, 25);
    CHECK(!at(held, 40, 90, kRed) && held.pixelColor(40, 40) != QColor(0, 0, 0)); // not run, and visibly so
    const QVector<SkippedEffect> skipped = skippedEffects(tl);
    CHECK(skipped.size() == 1 && skipped[0].effect == "code" && skipped[0].reason == "untrusted");
    Timeline frozen = tl;
    CHECK(CodeTrust::freeze(frozen));
    CodeTrust::trustScript(source);
    CHECK(!at(Check::renderFrame(frozen, kFormat, 25), 40, 90, kRed));
    CHECK(skippedEffects(tl).isEmpty());
    const QImage half = Check::renderFrame(tl, kFormat, 25);
    CHECK(at(half, 100, 90, kRed) && at(half, 200, 90, QColor(0, 0, 0)));
    CHECK(at(Check::renderFrame(tl, kFormat, 25, QSize(160, 90)), 50, 45, kRed)); // a smaller preview
    CHECK(at(Check::renderFrame(tl, kFormat, 25, {}, true), 200, 90, kNone));     // transparent where nothing is drawn
    // An error later in the clip: the placeholder there, the reason kept
    const QImage broken = Check::renderFrame(tl, kFormat, 45);
    CHECK(!at(broken, 100, 90, kRed));
    const CodeScene::Outcome o = CodeScene::lastError(1, tl.video[0].clips[0].title.code);
    CHECK(!o.ok && o.line == 2 && o.error.contains("nope"));
    // Split: the second part goes on where the first ended
    Clip a = codeClip(1, source), b = codeClip(2, source);
    a.out = 9;
    b.start = b.in = 10;
    const Timeline split = timelineOf({a, b});
    CHECK(Check::renderFrame(split, kFormat, 25) == half);
    // Moved and scaled like a title
    Clip small = codeClip(1, source);
    small.transform.zoomX = small.transform.zoomY = 0.5;
    const QImage zoomed = Check::renderFrame(timelineOf({small}), kFormat, 25);
    CHECK(at(zoomed, 100, 90, kRed) && at(zoomed, 60, 90, QColor(0, 0, 0)) && at(zoomed, 200, 90, QColor(0, 0, 0)));
}

// Trust says which language it is for: the same text approved as a shader does not run as a script (and back), not in
// this run and not through the record of the file
void testTrustLanguage()
{
    const QString text = body("ctx.fillRect(0,0,9,9) // both");
    const ProjectData shader = [&] {
        Clip c;
        c.id = 1;
        c.kind = ClipKind::Title;
        c.title.text = "x";
        c.out = 49;
        c.effects << EffectInstance{"shader", {{"code", text}}, true};
        ProjectData d;
        d.format = kFormat;
        d.timeline = timelineOf({c});
        return d;
    }();
    ProjectData script = shader;
    script.timeline = timelineOf({codeClip(1, text)});
    const QString path = "/nowhere/swap.schneidi";
    for (const auto& [approved, other] : {std::pair<const ProjectData*, const ProjectData*>{&shader, &script}, {&script, &shader}}) {
        CodeTrust::resetForTests();
        CodeTrust::trust(CodeTrust::codes(*approved));
        CHECK(CodeTrust::untrusted(*approved).isEmpty());
        CHECK_EQ(CodeTrust::untrusted(*other).size(), 1);
        CodeTrust::remember(path, CodeTrust::codes(*approved));
        CodeTrust::resetForTests();
        CHECK(!CodeTrust::admit(path, CodeTrust::codes(*other)));
        CHECK_EQ(CodeTrust::untrusted(*other).size(), 1);
        CHECK(CodeTrust::admit(path, CodeTrust::codes(*approved)));
        CHECK(CodeTrust::untrusted(*approved).isEmpty());
        CodeTrust::forget(path);
    }
    // A filter chain and a shader are two languages too
    ProjectData filter = shader;
    filter.timeline.video[0].clips[0].effects[0] = EffectInstance{"ffmpeg_filter", {{"chain", text}}, true};
    CodeTrust::resetForTests();
    CodeTrust::trust(CodeTrust::codes(shader));
    CHECK_EQ(CodeTrust::untrusted(filter).size(), 1);
    // A record from before 0.30 (sha1 over the bare texts, no language): it speaks for effects, never for a script -
    // also when a shader's text was made to look like one
    const auto oldRecord = [&](const QString& bare) {
        const QByteArray b = bare.toUtf8();
        const auto sha1 = [](const QByteArray& x) { return QString::fromLatin1(QCryptographicHash::hash(x, QCryptographicHash::Sha1).toHex()); };
        QSettings().setValue("trust/" + sha1(PathKey::of(path).toUtf8()), sha1(QByteArray::number(b.size()) + ':' + b));
    };
    for (const QString& bare : QStringList{text, "\x01script\x01" + text, "\x01" "code\x01" + text}) {
        oldRecord(bare);
        CodeTrust::resetForTests();
        CHECK(!CodeTrust::admit(path, CodeTrust::codes(script)));
        CHECK_EQ(CodeTrust::untrusted(script).size(), 1);
        ProjectData approved = shader;
        approved.timeline.video[0].clips[0].effects[0].params["code"] = bare;
        CHECK(CodeTrust::admit(path, CodeTrust::codes(approved)));
        CHECK(CodeTrust::untrusted(approved).isEmpty());
        CHECK_EQ(CodeTrust::untrusted(script).size(), 1);
    }
    CodeTrust::forget(path);
    CodeTrust::resetForTests();
}

// Two clips with the same script: what one of them ran into does not stop the other
void testNeighbours()
{
    QTemporaryDir dir;
    QImage small(10, 10, QImage::Format_RGB32), large(40, 40, QImage::Format_RGB32);
    small.fill(QColor(0, 255, 0));
    large.fill(QColor(0, 255, 0));
    CHECK(small.save(dir.filePath("small.png")) && large.save(dir.filePath("large.png")));
    const QString source = body("if (ctx.imageSize('logo').width > 20 && w === 320) while (true) {}\nctx.drawImage('logo', 0, 0, w, h)");
    ProjectData all;
    all.timeline = timelineOf({codeClip(1, source)});
    CodeTrust::trust(CodeTrust::codes(all));
    Clip a = codeClip(1, source), b = codeClip(2, source);
    a.title.code.images = {{"logo", dir.filePath("large.png")}};
    b.title.code.images = {{"logo", dir.filePath("small.png")}};
    CodeScene::setTimeLimit(150);
    for (int i = 0; i < 2; ++i) CHECK(!at(Check::renderFrame(timelineOf({a}), kFormat, i), 160, 90, kLime));
    CHECK(at(Check::renderFrame(timelineOf({b}), kFormat, 3), 160, 90, kLime));
    CHECK(at(Check::renderFrame(timelineOf({a}), {640, 360, {25, 1}}, 3), 160, 90, kLime)); // another format: tried again
    // Another frame rate or length: tried again as well, the script sees both
    for (const char* loop : {"if (input.fps === 25) while (true) {}\n", "if (input.duration < 3) while (true) {}\n"}) {
        const QString fragile = body(QString(loop) + "ctx.fillStyle = '#0f0'; ctx.fillRect(0, 0, w, h)");
        CodeTrust::trustScript(fragile);
        Clip c = codeClip(3, fragile);
        for (int i = 0; i < 2; ++i) CHECK(!at(Check::renderFrame(timelineOf({c}), kFormat, i), 160, 90, kLime));
        if (QByteArray(loop).contains("fps")) {
            CHECK(at(Check::renderFrame(timelineOf({c}), {320, 180, {30, 1}}, 3), 160, 90, kLime));
        } else {
            c.out = 149;
            CHECK(at(Check::renderFrame(timelineOf({c}), kFormat, 3), 160, 90, kLime));
        }
    }
    CodeScene::setTimeLimit(2000);
}

// In an export of another size a script keeps the pixels of its sequence, whatever the rounding of the smaller one
void testNestedSize()
{
    CodeTrust::resetForTests();
    const QString source = body("ctx.fillStyle = w === 1280 && h === 720 ? '#0f0' : '#f00'; ctx.fillRect(0, 0, w, h)");
    CodeTrust::trustScript(source);
    Timeline inner = timelineOf({codeClip(1, source)});
    inner.frameSize = QSize(1280, 720);
    Clip compound;
    compound.id = 2;
    compound.kind = ClipKind::Compound;
    compound.sequenceId = 7;
    compound.out = 49;
    Timeline tl = timelineOf({compound});
    tl.frameSize = QSize(1920, 1080);
    tl.nested = std::make_shared<const NestedTimelines>(NestedTimelines{{7, inner}});
    ProjectFormat small{640, 360, {25, 1}};
    scaleTimeline(tl, QSize(1920, 1080), small.size());
    Options o;
    o.format = small;
    o.mode = Mode::Export;
    o.timelineSize = QSize(1920, 1080);
    CHECK(at(Renderer(tl, o).render(5).toImage(), 320, 180, kLime));
}

// Trusted meanwhile: a cached render of the placeholder is not used any more
void testCacheKey()
{
    CodeTrust::resetForTests();
    const Clip c = codeClip(1, body("ctx.fillRect(0,0,3,3) // cache"));
    const QString before = RenderCache::key(c, kFormat);
    ProjectData d;
    d.timeline = timelineOf({c});
    CodeTrust::trust(CodeTrust::codes(d));
    CHECK(RenderCache::key(c, kFormat) != before);
}

// An export waits for a slow script (the preview does not), stops an endless one and a canceled one, and says what failed
void testExport()
{
    CodeTrust::resetForTests();
    const auto busy = [](int n, const QString& more) {
        return body(QString("let x = 0; for (let i = 0; i < %1; i++) x += Math.sqrt(i); ctx.fillStyle = x < 0 ? '#000000' : '#00ff00'; ctx.fillRect(0, 0, w, h); %2").arg(n).arg(more));
    };
    // About 160 ms of work on this computer, whatever it is
    QElapsedTimer clock;
    clock.start();
    CHECK(drawn(style(busy(200000, "// pace"))).outcome.ok);
    const QString slow = busy(int(200000 * 160.0 / std::max(1.0, clock.nsecsElapsed() / 1e6)), "// slow");
    CodeTrust::trustScript(slow);
    CodeScene::setTimeLimit(40);
    Options o;
    o.format = kFormat;
    o.gpu = false;
    const Timeline tl = timelineOf({codeClip(1, slow, 6)});
    {
        Renderer r(tl, o); // a preview's limit
        for (int f = 0; f < 3; ++f) CHECK(!at(r.render(f).toImage(), 160, 20, kLime, 40));
        CHECK(CodeScene::lastError(1, tl.video[0].clips[0].title.code).timeout);
    }
    o.file = true;
    o.parallelFrames = 3;
    {
        Renderer r(tl, o); // the preview's strikes do not count here
        std::vector<QImage> out(3);
        std::vector<std::thread> pool;
        for (int f = 0; f < 3; ++f) pool.emplace_back([&, f] { out[size_t(f)] = r.render(f).toImage(); });
        for (std::thread& t : pool) t.join();
        for (const QImage& img : out) CHECK(!img.isNull() && at(img, 160, 20, kLime));
        CHECK(CodeScene::lastFileError(1).ok);
    }
    const QString endless = body("while (true) {} // file");
    CodeTrust::trustScript(endless);
    const Timeline stuck = timelineOf({codeClip(2, endless, 6)});
    clock.restart();
    Renderer r(stuck, o);
    for (int f = 0; f < 5; ++f) CHECK(!r.render(f).isNull());
    CHECK(clock.elapsed() >= 2 * 40 * CodeScene::kFilePatience - 50 && clock.elapsed() < 4 * 40 * CodeScene::kFilePatience);
    CHECK(CodeScene::lastFileError(2).timeout);
    // Canceled: soon, and no error of the script
    CodeScene::setTimeLimit(2000);
    CodeScene::forgetFileError(2);
    std::atomic<bool> cancel{false};
    RenderHints hints;
    hints.cancel = &cancel;
    clock.restart();
    std::thread later([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        cancel = true;
    });
    CHECK(r.render(0, hints).isNull());
    later.join();
    CHECK(clock.elapsed() < 2000 && CodeScene::lastFileError(2).ok);
}

// An echo on a code clip: its copies are of the words and the trust of now, not of when the frames were first made
void testEchoHistory()
{
    CodeTrust::resetForTests();
    const QString source = body("ctx.fillStyle = input.words.length > 1 ? '#0000ff' : '#ff0000'; ctx.fillRect(t * 250, 0, 10, h); // echo");
    Clip c = codeClip(1, source);
    EffectRegistry::add(c, ::Comp::kEffectId);
    CompGraph g;
    g.nodes << CompNode{1, "clip", QPointF()} << CompNode{2, "echo", QPointF()};
    g.links << CompLink{1, 2, "src"};
    g.out = 2;
    EffectInstance& e = *EffectRegistry::instance(c, ::Comp::kEffectId);
    ::Comp::setGraph(e, g);
    e.params["n2.delay"] = 0.12;
    e.params["n2.opacity"] = 1.0;
    const auto timesOf = [](int words) {
        auto t = std::make_shared<CodeTimes>();
        for (int i = 0; i < words; ++i) t->words << CodeTimes::Word{i, i + 1, "a"};
        t->key = QByteArray::number(words);
        return CodeTimesRef{t};
    };
    c.title.code.times = timesOf(1);
    Options o;
    o.format = kFormat;
    o.mode = Mode::Preview;
    o.gpu = false;
    Renderer r(timelineOf({c}), o);
    for (int f = 5; f <= 14; ++f) r.render(f); // not trusted yet: the panel
    CodeTrust::trustScript(source);
    r.update(timelineOf({c}));
    CHECK(r.render(15).toImage() == Renderer(timelineOf({c}), o).render(15).toImage());
    for (int f = 5; f <= 14; ++f) r.render(f);
    c.title.code.times = timesOf(2);
    r.update(timelineOf({c}));
    const QImage after = r.render(15).toImage();
    CHECK(after == Renderer(timelineOf({c}), o).render(15).toImage());
    CHECK(at(after, 125, 90, kBlue)); // the copy of frame 12
}

// The pace check counts a code clip as moving (else every one was "5 s without a cut, zoom or text")
void testPace()
{
    const Timeline tl = timelineOf({codeClip(1, body(""), 200)});
    CHECK(ExportCheck::pace(tl, 0, 200, kFormat).still.isEmpty());
}

void testFile()
{
    QTemporaryDir dir;
    const QString picture = dir.filePath("logo.png"), path = dir.filePath("p.schneidi");
    QImage logo(8, 8, QImage::Format_RGB32);
    logo.fill(Qt::green);
    CHECK(logo.save(picture));
    ProjectData d;
    d.format = kFormat;
    const auto version = [&] { return QJsonDocument::fromJson(ProjectFile::toJson(d, path)).object().value("version").toInt(); };
    d.timeline = timelineOf({});
    CHECK_EQ(version(), 4); // projects without one keep opening in older versions
    Clip c = codeClip(1, "// My scene\nconst params = {n: 1, s: 'a', on: true};\n" + body("ctx.drawImage('logo', 0, 0, n, n)"));
    c.title.code.values = {{"n", 2.5}, {"s", "ä\"x"}, {"on", false}};
    c.title.code.images = {{"logo", picture}};
    c.title.code.seed = 7;
    CHECK_EQ(c.displayName(), QString("My scene"));
    d.timeline = timelineOf({c});
    CHECK_EQ(version(), 10); // an older version would open it as an empty title and lose the script with the next save
    QString error;
    CHECK(ProjectFile::save(d, path, &error));
    ProjectData back;
    CHECK(ProjectFile::load(path, &back, &error));
    if (CHECK(!back.timeline.video.isEmpty() && back.timeline.video[0].clips.size() == 1))
        CHECK(back.timeline.video[0].clips[0].title.code == c.title.code);
    // The project moved together with its picture
    QTemporaryDir other;
    CHECK(QFile::rename(picture, other.filePath("logo.png")) && QFile::rename(path, other.filePath("p.schneidi")));
    ProjectData moved;
    CHECK(ProjectFile::load(other.filePath("p.schneidi"), &moved, &error));
    CHECK_EQ(moved.timeline.video[0].clips[0].title.code.images.value("logo"), other.filePath("logo.png"));
    // Trust: code of a file from elsewhere is listed, and the record of the file brings it back
    CodeTrust::resetForTests();
    CHECK_EQ(CodeTrust::untrusted(back).size(), 1);
    CodeTrust::trustScript(c.title.code.source);
    CHECK(CodeTrust::untrusted(back).isEmpty());
}

void testEditor()
{
    CodeTrust::resetForTests();
    Project p;
    p.setFormat(kFormat);
    Selection sel;
    Editor ed(&p, &sel);
    ed.addTitle(0, -1, 0, TitleKind::Code);
    const Clip* c = nullptr;
    for (const Track& t : p.timeline().video)
        for (const Clip& x : t.clips) c = &x;
    if (!CHECK(c && c->title.isCode() && c->title.code.source == CodeClip::starter())) return;
    CHECK(!CodeClip::starter().isEmpty() && CodeTrust::isScriptTrusted(CodeClip::starter())); // schneidi's own
    const int id = c->id;
    const QString changed = body("ctx.fillRect(0,0,1,1)");
    ed.modifyClips({id}, "Code", [&](Clip& x) { x.title.code.source = changed; });
    CHECK_EQ(TimelineOps::findClip(p.timeline(), id)->title.code.source, changed);
    p.undoStack()->undo();
    CHECK_EQ(TimelineOps::findClip(p.timeline(), id)->title.code.source, CodeClip::starter());
    p.undoStack()->undo();
    CHECK(!TimelineOps::findClip(p.timeline(), id));
}

// The scenes people start from: they run, something always happens, and they are quick enough
void testScenes()
{
    QFile guide(":/schneidi/references/code.md");
    QStringList scenes{CodeClip::starter()};
    const QString path = Check::buildPath("SCHNEIDI_SOURCE_DIR") + "/skills/schneidi/references/code.md";
    QFile f(path);
    if (CHECK(f.open(QIODevice::ReadOnly))) {
        static const QRegularExpression block("```js\n(.*?)\n```", QRegularExpression::DotMatchesEverythingOption);
        auto it = block.globalMatch(QString::fromUtf8(f.readAll()).replace("\r\n", "\n"));
        while (it.hasNext()) scenes << it.next().captured(1);
    }
    if (!CHECK_EQ(scenes.size(), 5)) return;
    CHECK_EQ(scenes[0].trimmed(), scenes[2].trimmed()); // the starter is the guide's second scene: one to keep
    CodeTimes heard; // the last two follow the sound (test_code_clip_timing: from where)
    for (const auto& [from, text] : {std::pair{15, "Record"}, {27, "it,"}, {48, "drop"}, {60, "it,"}, {90, "done."}}) heard.words << CodeTimes::Word{from, from + 10, text};
    for (int i = 0; i < 10; ++i) heard.beats << CodeTimes::Beat{6 + i * 15, i % 4 == 0};
    heard.key = "scenes";
    const QString dump = qEnvironmentVariable("SCHNEIDI_PICTURE_DUMP");
    for (int i = 0; i < scenes.size(); ++i) {
        const ProjectFormat vertical{1080, 1920, {30, 1}};
        CodeStyle c = style(scenes[i]);
        if (i >= 3) c.times.data = std::make_shared<const CodeTimes>(heard);
        const CodeScene::Report r = CodeScene::check(c, vertical, 0, 5, {});
        if (!CHECK(r.outcome.ok)) std::printf("       scene %d at %.2f s: %s\n", i, r.at, qPrintable(r.outcome.text()));
        CHECK(!r.empty);
        for (const auto& [a, b] : r.still)
            if (!CHECK(a > 3.5)) std::printf("       scene %d still %.2f-%.2f s\n", i, a, b); // only the result is held
        std::printf("       scene %d: %.1f ms per 1080x1920 picture\n", i, r.msPerFrame);
        if (dump.isEmpty()) continue;
        for (int k = 0; k <= 10; ++k) {
            QImage img(1080, 1920, QImage::Format_ARGB32_Premultiplied);
            img.fill(Qt::black);
            QPainter p(&img);
            CodeScene::draw(p, c, {k * 0.49, 5, 30, QSizeF(1080, 1920)}, {});
            p.end();
            img.save(QString("%1/scene%2-%3.png").arg(dump).arg(i).arg(k, 2, 10, QChar('0')));
        }
    }
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("code-clip");
    if (!CodeScene::available()) {
        // Without Qt6Qml: the clip stays and says why, nothing crashes
        CHECK(!CodeScene::why().isEmpty() && !CodeScene::check(style(body("")), kFormat, 0, 1, {}).outcome.ok);
        const Timeline tl = timelineOf({codeClip(1, CodeClip::starter())});
        CHECK(Check::renderFrame(tl, kFormat, 5).pixelColor(40, 40) != QColor(0, 0, 0));
        CHECK_EQ(skippedEffects(tl).size(), 1);
        testFile();
        return Check::fails() ? 1 : Check::kSkip;
    }
    const std::pair<const char*, void (*)()> parts[] = {
        {"commands", testCommands}, {"determinism", testDeterminism}, {"facade", testFacade}, {"limits", testLimits}, {"output", testOutputLimits},
        {"watchdog", testWatchdog}, {"errors", testErrors}, {"trust", testTrustLanguage}, {"neighbours", testNeighbours}, {"nested", testNestedSize},
        {"cache", testCacheKey}, {"echo", testEchoHistory}, {"export", testExport}, {"render", testRender}, {"pace", testPace}, {"file", testFile}, {"editor", testEditor},
        {"scenes", testScenes}};
    for (const auto& [name, run] : parts) // one alone: test_code_clip <name>
        if (argc < 2 || QByteArray(argv[1]) == name) run();
    return Check::result();
}
