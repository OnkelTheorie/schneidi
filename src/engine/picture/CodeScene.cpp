// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/picture/CodeScene.h"

#include "core/CodeTiming.h"
#include "core/CodeTrust.h"
#include "core/I18n.h"
#include "engine/video/Compose.h"

#include <QElapsedTimer>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPainter>
#include <QPainterPath>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#ifdef SCHNEIDI_HAVE_QML
#include "engine/picture/CodeCanvas.h"

#include <QJSEngine>
#include <QJSValueIterator>
#include <QRegularExpression>
#endif

namespace Picture::CodeScene {

namespace {

std::atomic<int> g_limit{2000};

// What the user is told when nothing can be drawn: a visible panel over the whole picture, never an empty frame
void placeholder(QPainter& p, QSizeF size, const QString& title, const QString& message)
{
    const double unit = std::min(size.width(), size.height()) / 100;
    p.setRenderHint(QPainter::Antialiasing);
    p.fillRect(QRectF(QPointF(0, 0), size), QColor(28, 30, 34));
    p.setPen(QPen(QColor(230, 160, 40), unit * 0.8, Qt::DashLine));
    p.setBrush(Qt::NoBrush);
    p.drawRect(QRectF(QPointF(0, 0), size).adjusted(unit * 3, unit * 3, -unit * 3, -unit * 3));
    QFont font(TitleStyle{}.fontFamily());
    font.setPixelSize(std::max(4, int(unit * 6)));
    font.setBold(true);
    p.setFont(font);
    p.setPen(QColor(230, 160, 40));
    const QRectF area = QRectF(QPointF(0, 0), size).adjusted(unit * 8, unit * 8, -unit * 8, -unit * 8);
    p.drawText(QRectF(area.x(), area.y(), area.width(), area.height() / 2 - unit * 2), Qt::AlignHCenter | Qt::AlignBottom | Qt::TextWordWrap, title);
    font.setPixelSize(std::max(4, int(unit * 4)));
    font.setBold(false);
    p.setFont(font);
    p.setPen(QColor(225, 225, 225));
    p.drawText(QRectF(area.x(), area.center().y() + unit * 2, area.width(), area.height() / 2 - unit * 2),
               Qt::AlignHCenter | Qt::AlignTop | Qt::TextWrapAnywhere | Qt::TextWordWrap, message.left(400));
}

// Errors of this run, one per clip: they count while `key` (script, values, seed, files) is what the clip has now
struct Record {
    QString key;
    Moment at; // the size, frame rate and length it ran with: a script sees them, others are tried again
    Outcome last;
    int strikes = 0;
};
bool sameShape(const Moment& a, const Moment& b) { return a.size == b.size && a.fps == b.fps && a.duration == b.duration; }
std::mutex g_recordMutex;
QHash<int, Record>& records()
{
    static QHash<int, Record> r;
    return r;
}
QString keyOf(const CodeStyle& c)
{
    QString files;
    for (auto it = c.images.cbegin(); it != c.images.cend(); ++it) {
        const QFileInfo f(it.value());
        files += QStringLiteral("%1=%2:%3:%4|").arg(it.key(), it.value()).arg(f.size()).arg(f.lastModified().toMSecsSinceEpoch());
    }
    return QString::number(c.seed) + QLatin1Char('|') + QString::fromLatin1(c.times.key()) + QLatin1Char('|') + files
           + QString::fromUtf8(QJsonDocument(QJsonObject::fromVariantMap(c.values)).toJson(QJsonDocument::Compact)) + c.source;
}
Record recordOf(int clip, const CodeStyle& c) // g_recordMutex held
{
    const auto it = records().constFind(clip);
    return it != records().cend() && it->key == keyOf(c) ? *it : Record{};
}
void noteError(const CodeStyle& c, const Moment& at, const Outcome& o)
{
    std::lock_guard lock(g_recordMutex);
    if (records().size() > 200) records().clear();
    Record& r = records()[at.clip];
    if (const QString key = keyOf(c); r.key != key || !sameShape(r.at, at)) r = Record{key, at, {}, 0};
    const bool first = r.last.ok;
    r.last = o;
    if (o.timeout) ++r.strikes;
    if (first) qWarning("Code clip: %s", qPrintable(o.text()));
}

} // namespace

QString Outcome::text() const
{
    return ok ? QString() : line > 0 ? QStringLiteral("line %1: %2").arg(line).arg(error) : error;
}

void setTimeLimit(int ms) { g_limit = std::max(1, ms); }
int timeLimit() { return g_limit; }

Outcome lastError(int clip, const CodeStyle& code)
{
    std::lock_guard lock(g_recordMutex);
    return recordOf(clip, code).last;
}
void retry(int clip)
{
    std::lock_guard lock(g_recordMutex);
    records().remove(clip);
}

Images readImages(const CodeStyle& code, bool standIn)
{
    Images out;
    for (auto it = code.images.cbegin(); it != code.images.cend(); ++it) {
        const bool file = QFileInfo(it.value()).isFile();
        QImage img;
        if (file) {
            QImageReader reader(it.value());
            reader.setAutoTransform(true);
            img = reader.read();
        }
        if (img.isNull()) {
            if (!file && !standIn) continue;
            img = QImage(640, 360, QImage::Format_RGB32);
            img.fill(Qt::gray);
        }
        out.insert(it.key(), img);
    }
    return out;
}

#ifdef SCHNEIDI_HAVE_QML

namespace {

// Stops scripts that take too long. One thread for all engines, started with the first picture and never ended: it
// must not be joined while the process or a rendering thread goes down (on Windows that can block for good), so its
// data is never freed either.
class Watchdog {
public:
    static Watchdog& instance()
    {
        static Watchdog* w = new Watchdog;
        return *w;
    }
    quint64 arm(QJSEngine* js, int ms)
    {
        std::lock_guard lock(m_mutex);
        if (!m_started) {
            std::thread([this] { run(); }).detach();
            m_started = true;
        }
        const quint64 id = ++m_last;
        m_entries[id] = {js, Clock::now() + std::chrono::milliseconds(ms), false};
        m_wake.notify_one();
        return id;
    }
    // True = it was stopped. The engine is not touched any more afterwards
    bool disarm(quint64 id)
    {
        std::lock_guard lock(m_mutex);
        const auto it = m_entries.find(id);
        const bool fired = it->second.fired;
        m_entries.erase(it);
        return fired;
    }

private:
    using Clock = std::chrono::steady_clock;
    struct Entry {
        QJSEngine* js;
        Clock::time_point until;
        bool fired;
    };
    void run()
    {
        std::unique_lock lock(m_mutex);
        for (;;) {
            auto next = Clock::time_point::max();
            const auto now = Clock::now();
            for (auto& [id, e] : m_entries) {
                if (e.fired) continue;
                if (e.until <= now) {
                    e.fired = true;
                    e.js->setInterrupted(true); // may be called from any thread
                } else next = std::min(next, e.until);
            }
            if (next == Clock::time_point::max()) m_wake.wait(lock);
            else m_wake.wait_until(lock, next);
        }
    }
    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::map<quint64, Entry> m_entries;
    quint64 m_last = 0;
    bool m_started = false;
};

// The engine of one thread
struct Host {
    QJSEngine js;
    Canvas canvas{&js};
    QJSValue ctx, seed, params, draw;
    QString broken; // the prelude itself failed
    struct Script {
        QJSValue factory;
        QVector<Param> params;
        Outcome outcome;
    };
    QHash<QString, Script> scripts;

    Host()
    {
        QJSEngine::setObjectOwnership(&canvas, QJSEngine::CppOwnership);
        QFile f(QStringLiteral(":/codeclip/prelude.js"));
        if (!f.open(QIODevice::ReadOnly)) {
            broken = QStringLiteral("prelude missing");
            return;
        }
        const QJSValue api = js.evaluate(QString::fromUtf8(f.readAll()), QStringLiteral("prelude"));
        if (api.isError()) {
            broken = QStringLiteral("prelude line %1: %2").arg(api.property("lineNumber").toInt()).arg(api.toString());
            return;
        }
        ctx = api.property(QStringLiteral("open")).call({js.newQObject(&canvas)});
        seed = api.property(QStringLiteral("seed"));
        params = api.property(QStringLiteral("params"));
        draw = api.property(QStringLiteral("draw"));
    }
};

std::unique_ptr<Host>& hostSlot()
{
    thread_local std::unique_ptr<Host> h;
    return h;
}
Host& host()
{
    std::unique_ptr<Host>& h = hostSlot();
    if (!h) h = std::make_unique<Host>();
    return *h;
}

Outcome failed(const QString& error, int line = 0)
{
    Outcome o;
    o.ok = false;
    o.error = error;
    o.line = line;
    return o;
}

// An error of the engine in words, with the line of the script (the first of the call stack that lies in it: the
// engine's own number is wrong for a stack overflow, and an error in a helper is reported where it was called)
Outcome outcomeOf(const QJSValue& e, int lines)
{
    QString text = e.toString().section(QLatin1Char('\n'), 0, 0);
    static const QRegularExpression address(QStringLiteral("\\S*Canvas\\(0x[0-9a-fA-F]+\\)|(object )?\\[object ctx\\]"));
    text.replace(address, QStringLiteral("ctx"));
    if (text.contains(QLatin1String("Unable to determine callable overload")))
        text = QStringLiteral("TypeError: a ctx command got too few or wrong values");
    else if (text == QLatin1String("TypeError: Type error"))
        text = QStringLiteral("TypeError: a property that does not exist on ctx was set, a fixed object was changed or a "
                              "member of null/undefined was read");
    int line = 0;
    static const QRegularExpression place(QStringLiteral("scene:(\\d+)"));
    auto it = place.globalMatch(e.property(QStringLiteral("stack")).toString());
    while (it.hasNext() && line == 0)
        if (const int n = it.next().captured(1).toInt(); n >= 1 && n <= lines) line = n;
    if (line == 0 && e.property(QStringLiteral("fileName")).toString().endsWith(QLatin1String("scene")))
        if (const int n = e.property(QStringLiteral("lineNumber")).toInt(); n >= 1) line = std::min(n, lines);
    return failed(text.left(300), line);
}

Outcome timedOut()
{
    Outcome o = failed(QStringLiteral("stopped after %1 s for one picture (an endless loop, or far too much to draw)")
                           .arg(g_limit / 1000.0));
    o.timeout = true;
    return o;
}

// Runs `call` with the time limit. A stopped engine is thrown away (stopped = the caller must not use it again)
// `read` looks at the result within the limit too: getters and toString() of a script are script as well, and so is the
// text of an error
Outcome limited(Host& h, int lines, const std::function<QJSValue()>& call, QJSValue* result = nullptr,
                const std::function<Outcome(const QJSValue&)>& read = {})
{
    const quint64 id = Watchdog::instance().arm(&h.js, g_limit);
    const QJSValue r = call();
    Outcome o;
    if (!h.js.isInterrupted()) {
        if (r.isError()) o = outcomeOf(r, lines);
        else if (read) o = read(r);
        h.js.catchError(); // one thrown while reading
    }
    if (Watchdog::instance().disarm(id)) return timedOut();
    if (o.ok && result) *result = r;
    return o;
}

int lineCount(const QString& s) { return int(s.count(QLatin1Char('\n'))) + 1; }

const QStringList kReserved{"duration", "fps", "seed"};

Outcome readParams(const QJSValue& declared, QVector<Param>& out)
{
    if (!declared.isObject()) return failed(QStringLiteral("params must be an object: const params = {title: \"Hello\", count: 3}"));
    QJSValueIterator it(declared);
    while (it.hasNext()) {
        it.next();
        Param p;
        p.name = it.name();
        if (kReserved.contains(p.name)) return failed(QStringLiteral("params: '%1' is always there (input.%1), choose another name").arg(p.name));
        QJSValue v = it.value();
        if (v.isObject() && !v.isArray()) {
            p.type = v.property(QStringLiteral("type")).toString();
            const QJSValue label = v.property(QStringLiteral("label"));
            if (label.isString()) p.label = label.toString().left(60);
            if (v.property(QStringLiteral("min")).isNumber()) p.min = v.property(QStringLiteral("min")).toNumber();
            if (v.property(QStringLiteral("max")).isNumber()) p.max = v.property(QStringLiteral("max")).toNumber();
            v = v.property(QStringLiteral("default"));
        }
        QColor c;
        if (p.type.isEmpty() || p.type == QLatin1String("undefined"))
            p.type = v.isNumber() ? "number" : v.isBool() ? "bool" : v.toString().startsWith('#') && parseColor(v.toString(), &c) ? "color" : "text";
        if (p.type == QLatin1String("number") && v.isNumber()) p.value = v.toNumber();
        else if (p.type == QLatin1String("bool") && v.isBool()) p.value = v.toBool();
        else if (p.type == QLatin1String("text") && v.isString()) p.value = v.toString();
        else if (p.type == QLatin1String("color") && parseColor(v.toString(), &c)) p.value = v.toString();
        else return failed(QStringLiteral("params.%1: type number, text, color or bool with a fitting default").arg(p.name));
        out << p;
        if (out.size() > 64) return failed(QStringLiteral("more than 64 params"));
    }
    return {};
}

// The script compiled in this thread's engine (kept for the next pictures)
Host::Script script(const QString& source)
{
    Host& h = host();
    Host::Script s;
    if (!h.broken.isEmpty()) {
        s.outcome = failed(h.broken);
        return s;
    }
    if (const auto it = h.scripts.constFind(source); it != h.scripts.cend()) return *it;
    if (h.scripts.size() >= 8) h.scripts.clear();
    if (source.size() > 500000) {
        s.outcome = failed(QStringLiteral("the script is longer than 500000 characters"));
        return s;
    }
    const int lines = lineCount(source);
    // One function around the script, called anew for every picture. It begins in the script's first line: the lines of
    // errors are the script's
    const QString wrapped = QLatin1String("(function(){\"use strict\";") + source
                            + QLatin1String("\n;return {draw: typeof draw === \"undefined\" ? undefined : draw, "
                                            "params: typeof params === \"undefined\" ? {} : params}})");
    s.outcome = limited(h, lines, [&] { return h.js.evaluate(wrapped, QStringLiteral("scene")); }, &s.factory);
    if (s.outcome.ok && !s.factory.isCallable()) s.outcome = failed(QStringLiteral("the script closes more brackets than it opens"));
    if (s.outcome.ok) {
        s.outcome = limited(h, lines, [&] {
            h.seed.call({1});
            return h.params.call({s.factory});
        }, nullptr,
                            [&](const QJSValue& declared) { return readParams(declared, s.params); });
    }
    if (s.outcome.timeout) {
        s.factory = {};
        hostSlot().reset();
        return s;
    }
    h.scripts.insert(source, s);
    return s;
}

QVariant valueOf(const Param& p, const QMap<QString, QVariant>& values)
{
    const QVariant v = values.value(p.name);
    if (!v.isValid()) return p.value;
    if (p.type == QLatin1String("number")) {
        bool ok = false;
        const double d = v.toDouble(&ok);
        if (!ok || !std::isfinite(d)) return p.value;
        return p.max > p.min ? std::clamp(d, p.min, p.max) : d;
    }
    if (p.type == QLatin1String("bool")) return v.toBool();
    QColor c;
    if (p.type == QLatin1String("color")) return parseColor(v.toString(), &c) ? v.toString() : p.value;
    return v.toString();
}

// input.words: [{text, start, end}], input.beats: [{t, strong}] in seconds. Divided like the picture's t: what starts at a
// frame is there in exactly that frame
QJSValue wordsOf(QJSEngine& js, const CodeTimes* times, double fps)
{
    const int n = times ? int(times->words.size()) : 0;
    QJSValue list = js.newArray(uint(n));
    for (int i = 0; i < n; ++i) {
        const CodeTimes::Word& w = times->words[i];
        QJSValue o = js.newObject();
        o.setProperty(QStringLiteral("text"), w.text);
        o.setProperty(QStringLiteral("start"), w.from / fps);
        o.setProperty(QStringLiteral("end"), w.to / fps);
        list.setProperty(quint32(i), o);
    }
    return list;
}
QJSValue beatsOf(QJSEngine& js, const CodeTimes* times, double fps)
{
    const int n = times ? int(times->beats.size()) : 0;
    QJSValue list = js.newArray(uint(n));
    for (int i = 0; i < n; ++i) {
        QJSValue o = js.newObject();
        o.setProperty(QStringLiteral("t"), times->beats[i].at / fps);
        o.setProperty(QStringLiteral("strong"), times->beats[i].strong);
        list.setProperty(quint32(i), o);
    }
    return list;
}

} // namespace

bool available() { return true; }
QString why() { return {}; }

Outcome draw(QPainter& painter, const CodeStyle& code, const Moment& at, const Images& images)
{
    Host::Script s = script(code.source);
    if (!s.outcome.ok) return s.outcome;
    Host& h = host();
    painter.save();
    painter.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing | QPainter::SmoothPixmapTransform);
    // Everything that touches the engine is within the limit, the preparation too
    Outcome o = limited(h, lineCount(code.source), [&] {
        QJSValue input = h.js.newObject();
        const double fps = at.fps > 0 ? at.fps : 25;
        const QJSValue words = wordsOf(h.js, code.times.data.get(), fps), beats = beatsOf(h.js, code.times.data.get(), fps);
        input.setProperty(QStringLiteral("words"), words); // a param of that name takes its place
        input.setProperty(QStringLiteral("beats"), beats);
        for (const Param& p : s.params) input.setProperty(p.name, h.js.toScriptValue(valueOf(p, code.values)));
        input.setProperty(QStringLiteral("duration"), at.duration);
        input.setProperty(QStringLiteral("fps"), at.fps);
        input.setProperty(QStringLiteral("seed"), code.seed);
        h.seed.call({code.seed});
        h.canvas.begin(&painter, &images);
        return h.draw.call({s.factory, h.ctx, at.t, at.size.width(), at.size.height(), input, words, beats});
    });
    if (!o.ok && code.times.data) o.error = CodeTiming::withoutSpoken(o.error, *code.times.data);
    h.canvas.finish();
    painter.restore();
    if (o.timeout) {
        // s.factory still belongs to the engine: it goes with this scope, the engine right after its last value
        s.factory = {};
        hostSlot().reset();
    }
    return o;
}

QVector<Param> params(const QString& source, Outcome* outcome)
{
    const Host::Script s = script(source);
    if (outcome) *outcome = s.outcome;
    return s.outcome.ok ? s.params : QVector<Param>();
}

#else

bool available() { return false; }
QString why() { return T("Diese schneidi-Version wurde ohne Qt6Qml gebaut und kann keine Code-Clips zeichnen."); }
bool parseColor(const QString& text, QColor* out)
{
    *out = QColor(text);
    return out->isValid();
}
Outcome draw(QPainter&, const CodeStyle&, const Moment&, const Images&)
{
    Outcome o;
    o.ok = false;
    o.error = why();
    return o;
}
QVector<Param> params(const QString&, Outcome* outcome)
{
    if (outcome) {
        outcome->ok = false;
        outcome->error = why();
    }
    return {};
}

#endif

Report check(const CodeStyle& code, const ProjectFormat& format, double from, double duration, const Images& images)
{
    Report r;
    r.params = params(code.source, &r.outcome);
    if (!r.outcome.ok) return r;
    Moment m;
    m.duration = from + duration;
    m.fps = format.rate.fps();
    m.size = QSizeF(format.width, format.height);
    const auto picture = [&](double t, double scale) {
        QImage img(std::max(1, int(format.width * scale)), std::max(1, int(format.height * scale)), QImage::Format_ARGB32_Premultiplied);
        img.fill(Qt::transparent);
        QPainter p(&img);
        p.scale(img.width() / m.size.width(), img.height() / m.size.height());
        m.t = t;
        r.outcome = draw(p, code, m, images);
        return img;
    };
    // Small pictures a quarter of a second apart (fewer in a long clip), the last frame too
    const double last = std::max(0.0, duration - 1 / std::max(1.0, m.fps));
    const int n = std::clamp(int(std::ceil(last / 0.25)), 1, 80);
    const double scale = 240.0 / std::max(format.width, format.height);
    const auto same = [](const QImage& a, const QImage& b) {
        int differs = 0;
        for (int y = 0; y < a.height(); ++y) {
            const auto *p = reinterpret_cast<const QRgb*>(a.constScanLine(y)), *q = reinterpret_cast<const QRgb*>(b.constScanLine(y));
            for (int x = 0; x < a.width(); ++x)
                differs += std::abs(qRed(p[x]) - qRed(q[x])) + std::abs(qGreen(p[x]) - qGreen(q[x]))
                               + std::abs(qBlue(p[x]) - qBlue(q[x])) + std::abs(qAlpha(p[x]) - qAlpha(q[x])) > 40;
        }
        return differs * 1000 < a.width() * a.height(); // under 0.1 % of the picture
    };
    r.empty = true;
    QImage before;
    double since = from, t = from;
    const auto endStill = [&](double until) {
        if (until - since > 1.0 + 1e-6) r.still << qMakePair(since, until);
    };
    QElapsedTimer spent;
    spent.start();
    for (int i = 0; i <= n && spent.elapsed() < 4000; ++i) {
        t = from + last * i / n;
        const QImage img = picture(t, scale);
        if (!r.outcome.ok) {
            r.at = t;
            return r;
        }
        if (r.empty)
            for (int y = 0; y < img.height() && r.empty; ++y) {
                const auto* line = reinterpret_cast<const QRgb*>(img.constScanLine(y));
                r.empty = std::all_of(line, line + img.width(), [](QRgb p) { return qAlpha(p) == 0; });
            }
        if (!before.isNull() && same(before, img)) continue;
        if (!before.isNull()) endStill(t);
        before = img;
        since = t;
    }
    endStill(t);
    // The time at full size
    std::vector<double> ms;
    for (double k : {0.3, 0.5, 0.7}) {
        QElapsedTimer clock;
        clock.start();
        picture(from + last * k, 1);
        ms.push_back(clock.nsecsElapsed() / 1e6);
        if (!r.outcome.ok) {
            r.at = from + last * k;
            return r;
        }
    }
    std::sort(ms.begin(), ms.end());
    r.msPerFrame = ms[1];
    return r;
}

void paint(uint8_t* rgba, int w, int h, QPoint origin, QSize output, const CodeStyle& code, const Moment& at,
           const Images& images, double opacity, double scale, double rise)
{
    if (w <= 0 || h <= 0 || output.isEmpty() || at.size.isEmpty()) return;
    QImage img(w, h, QImage::Format_ARGB32_Premultiplied);
    const auto place = [&](QPainter& p, bool moved) {
        p.translate(-origin.x(), -origin.y());
        p.scale(output.width() / at.size.width(), output.height() / at.size.height());
        if (!moved) return;
        p.translate(at.size.width() / 2, at.size.height() / 2 - rise);
        p.scale(scale, scale);
        p.translate(-at.size.width() / 2, -at.size.height() / 2);
    };
    QString title, message;
    if (!available()) {
        title = T("Code-Clip");
        message = why();
    } else if (!CodeTrust::isScriptTrusted(code.source)) {
        title = T("Code-Clip nicht ausgeführt");
        message = T("Der Code stammt aus einem fremden Projekt und wurde noch nicht erlaubt (Inspektor › Code).");
    } else {
        Record known;
        {
            std::lock_guard lock(g_recordMutex);
            known = recordOf(at.clip, code);
            if (!sameShape(known.at, at)) known = {};
        }
        Outcome o = known.last;
        if (known.strikes < kStrikes) {
            img.fill(Qt::transparent);
            QPainter p(&img);
            place(p, true);
            o = draw(p, code, at, images);
            if (!o.ok) noteError(code, at, o);
        }
        if (!o.ok) {
            title = o.line > 0 ? T("Fehler im Code, Zeile %1").arg(o.line) : T("Fehler im Code");
            message = o.error;
        }
    }
    if (!title.isEmpty()) {
        img.fill(Qt::transparent);
        QPainter p(&img);
        place(p, false);
        placeholder(p, at.size, title, message);
    }
    const QImage straight = img.convertToFormat(QImage::Format_RGBA8888);
    Compose::over(rgba, straight.constBits(), w, h, opacity);
}

} // namespace Picture::CodeScene
