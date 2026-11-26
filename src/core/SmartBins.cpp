// SPDX-License-Identifier: AGPL-3.0-only
#include "core/SmartBins.h"

#include "core/I18n.h"
#include "core/NameMatch.h"

#include <QJsonArray>
#include <QStringList>

#include <algorithm>
#include <cmath>

namespace SmartBins {

namespace {

const struct {
    PoolFilter::Kind kind;
    const char* id;
    const char* name;
} kKinds[] = {{PoolFilter::Video, "video", N_("Video")},
              {PoolFilter::Audio, "audio", N_("Audio")},
              {PoolFilter::Image, "image", N_("Standbilder")},
              {PoolFilter::Timeline, "timeline", N_("Timelines")}};

const struct {
    SmartRules::Shape shape;
    const char* id;
    const char* name;
} kShapes[] = {{SmartRules::Shape::Landscape, "landscape", N_("Querformat")},
               {SmartRules::Shape::Portrait, "portrait", N_("Hochformat")},
               {SmartRules::Shape::Square, "square", N_("Quadratisch")}};

// One rule's result per set rule; all (or any) of them decide
struct Tally {
    bool any;
    int set = 0, hit = 0;
    void add(bool ok)
    {
        ++set;
        hit += ok;
    }
    bool result() const { return set == 0 || (any ? hit > 0 : hit == set); }
};

bool inRange(double v, double min, double max)
{
    return (min <= 0 || v >= min - 1e-9) && (max <= 0 || v <= max + 1e-9);
}

} // namespace

bool matches(const SmartRules& r, const MediaInfo& m, const Facts& f, double projectFps)
{
    if (r.bin > 0 && !f.inBin) return false; // the scope, whatever `any` says
    Tally t{r.any};
    if (!r.words.trimmed().isEmpty())
        t.add(NameMatch::matches(NameMatch::queryWords(r.words), QStringList{m.name} + poolSearchWords(m, f.picture, f.fps)));
    if (r.kinds) t.add(r.kinds & PoolFilter::kindOf(m));
    if (!r.flags.isEmpty())
        t.add(std::any_of(m.flags.cbegin(), m.flags.cend(), [&](const QString& id) { return r.flags.contains(id); }));
    if (!r.colors.isEmpty()) t.add(r.colors.contains(m.clipColor.isEmpty() ? QString::fromLatin1(PoolFilter::NoColor) : m.clipColor));
    if (r.used >= 0) t.add(f.used == (r.used == 1));
    const bool picture = m.hasVideo && f.picture.width() > 0 && f.picture.height() > 0;
    if (r.shape != SmartRules::Shape::Any) {
        // The shape the clips show: a file marked stretched (4:3 recordings) counts at its marked shape
        double w = f.picture.width(), h = f.picture.height();
        if (picture && m.pictureAspect > 0) w = h * m.pictureAspect;
        const double ratio = picture ? w / h : 0;
        const bool square = picture && std::abs(ratio - 1) < 0.02;
        t.add(picture
              && (r.shape == SmartRules::Shape::Square ? square
                  : r.shape == SmartRules::Shape::Portrait ? !square && ratio < 1
                                                            : !square && ratio > 1));
    }
    if (r.minSize > 0) t.add(picture && std::min(f.picture.width(), f.picture.height()) >= r.minSize);
    if (r.minFps > 0 || r.maxFps > 0) t.add(picture && !m.isImage && f.fps > 0 && inRange(f.fps, r.minFps, r.maxFps));
    if (r.minSeconds > 0 || r.maxSeconds > 0)
        t.add(!m.isImage && projectFps > 0 && inRange(m.length / projectFps, r.minSeconds, r.maxSeconds));
    if (r.transcript >= 0)
        t.add(std::any_of(m.transcripts.cbegin(), m.transcripts.cend(), [](const MediaTranscript& x) { return !x.words.isEmpty(); })
              == (r.transcript == 1));
    if (r.needsDate())
        t.add(f.date.isValid() && (!r.from.isValid() || f.date >= r.from) && (!r.to.isValid() || f.date <= r.to));
    return t.result();
}

bool matches(const SmartRules& r, const Sequence& s, double seconds, bool inBin)
{
    if (r.bin > 0 && !inBin) return false;
    Tally t{r.any};
    if (!r.words.trimmed().isEmpty())
        t.add(NameMatch::matches(NameMatch::queryWords(r.words), QStringList{s.name, T("Timeline"), "timeline"}));
    if (r.kinds) t.add(r.kinds & PoolFilter::Timeline);
    if (!r.flags.isEmpty()) t.add(false);
    if (!r.colors.isEmpty()) t.add(false);
    if (r.used >= 0) t.add(false);
    if (r.shape != SmartRules::Shape::Any) t.add(false);
    if (r.minSize > 0) t.add(false);
    if (r.minFps > 0 || r.maxFps > 0) t.add(false);
    if (r.minSeconds > 0 || r.maxSeconds > 0) t.add(inRange(seconds, r.minSeconds, r.maxSeconds));
    if (r.transcript >= 0) t.add(false);
    if (r.needsDate()) t.add(false);
    return t.result();
}

const QVector<SmartBin>& builtIns()
{
    static const QVector<SmartBin> list = [] {
        SmartBin unused{-1, N_("Unbenutzt"), {}};
        unused.rules.used = 0;
        SmartBin vertical{-2, N_("Hochformat"), {}};
        vertical.rules.shape = SmartRules::Shape::Portrait;
        SmartBin speech{-3, N_("Mit Sprache"), {}};
        speech.rules.transcript = 1;
        return QVector<SmartBin>{unused, vertical, speech};
    }();
    return list;
}

NameClash nameClash(const QString& name, const QVector<SmartBin>& own, int self)
{
    const QString n = name.trimmed();
    if (n.isEmpty()) return NameClash::None;
    for (const SmartBin& b : builtIns()) {
        const QByteArray id = b.name.toUtf8();
        for (const QString& known : {b.name, T(id.constData()), I18n::translate("en", id.constData())})
            if (known.compare(n, Qt::CaseInsensitive) == 0) return NameClash::BuiltIn;
    }
    for (const SmartBin& b : own)
        if (b.id != self && b.name.compare(n, Qt::CaseInsensitive) == 0) return NameClash::Taken;
    return NameClash::None;
}

QString nameClashText(NameClash clash, const QString& name)
{
    switch (clash) {
    case NameClash::BuiltIn: return T("„%1“ ist der Name eines eingebauten Smart Bins – bitte einen anderen wählen").arg(name.trimmed());
    case NameClash::Taken: return T("Einen Smart Bin „%1“ gibt es schon – bitte einen anderen Namen wählen").arg(name.trimmed());
    case NameClash::None: break;
    }
    return {};
}

QString freeName(const QString& name, const QVector<SmartBin>& own)
{
    const QString n = name.trimmed();
    if (nameClash(n, own) == NameClash::None) return n;
    for (int i = 2;; ++i)
        if (const QString next = QString("%1 %2").arg(n).arg(i); nameClash(next, own) == NameClash::None) return next;
}

SmartRules fromFilter(const PoolFilter& filter, const QString& search)
{
    SmartRules r;
    r.words = search.trimmed();
    r.kinds = filter.kinds;
    r.flags = filter.flags;
    r.colors = filter.colors;
    return r;
}

namespace {

// How many of the rules `any` counts are set
int setRules(const SmartRules& r)
{
    return !r.words.trimmed().isEmpty() + (r.kinds != 0) + !r.flags.isEmpty() + !r.colors.isEmpty() + (r.used >= 0)
           + (r.shape != SmartRules::Shape::Any) + (r.minSize > 0) + (r.minFps > 0 || r.maxFps > 0)
           + (r.minSeconds > 0 || r.maxSeconds > 0) + (r.transcript >= 0) + r.needsDate();
}

} // namespace

SmartRules narrowed(const SmartRules& base, const PoolFilter& filter, const QString& search, int bin, bool* exact)
{
    SmartRules r = base;
    bool same = true;
    const QString words = search.trimmed();
    const bool narrowing = !words.isEmpty() || filter.active();
    if (narrowing && r.any) {
        // One rule (or none) is the same with `all`; several of `any` narrowed further cannot be said in one set
        if (setRules(r) > 1) same = false;
        r.any = false;
    }
    if (!words.isEmpty()) r.words = r.words.trimmed().isEmpty() ? words : r.words.trimmed() + ' ' + words;
    // A file has one kind and one clip colour: both lists at once = what they share (exact unless they share nothing)
    if (filter.kinds) {
        if (r.kinds && !(r.kinds & filter.kinds)) same = false;
        r.kinds = r.kinds && (r.kinds & filter.kinds) ? r.kinds & filter.kinds : filter.kinds;
    }
    if (!filter.colors.isEmpty()) {
        const QSet<QString> both = r.colors.isEmpty() ? filter.colors : QSet<QString>(r.colors).intersect(filter.colors);
        if (both.isEmpty()) same = false;
        r.colors = both.isEmpty() ? filter.colors : both;
    }
    // A file has several flags: "one of A" and "one of B" is one list only when the lists are the same
    if (!filter.flags.isEmpty()) {
        if (!r.flags.isEmpty() && r.flags != filter.flags) {
            same = false;
            const QSet<QString> both = QSet<QString>(r.flags).intersect(filter.flags);
            r.flags = both.isEmpty() ? filter.flags : both;
        } else {
            r.flags = filter.flags;
        }
    }
    if (bin > 0) {
        if (r.bin > 0 && r.bin != bin) same = false;
        r.bin = bin;
    }
    if (exact) *exact = same;
    return r;
}

QString summary(const SmartRules& r, const QString& binName)
{
    QStringList parts;
    if (r.bin > 0) parts << (binName.isEmpty() ? T("in einem gelöschten Ordner") : T("in „%1“").arg(binName));
    if (!r.words.trimmed().isEmpty()) parts << T("„%1“").arg(r.words.trimmed()); // quotes of the UI language
    PoolFilter f;
    f.kinds = r.kinds;
    f.flags = r.flags;
    f.colors = r.colors;
    if (const QString s = f.summary(); !s.isEmpty()) parts << s;
    if (r.used == 0) parts << T("Unbenutzt");
    if (r.used == 1) parts << T("In einer Timeline");
    for (const auto& s : kShapes)
        if (s.shape == r.shape) parts << T(s.name);
    if (r.minSize > 0) parts << T("ab %1p").arg(r.minSize);
    const auto range = [](double min, double max, const QString& unit) {
        const auto n = [](double v) { return QString::number(v, 'g', 6).replace('.', I18n::decimalPoint()); };
        if (min > 0 && max > 0) return QStringLiteral("%1–%2 %3").arg(n(min), n(max), unit);
        return min > 0 ? T("ab %1").arg(n(min) + ' ' + unit) : T("bis %1").arg(n(max) + ' ' + unit);
    };
    if (r.minFps > 0 || r.maxFps > 0) parts << range(r.minFps, r.maxFps, QStringLiteral("fps"));
    if (r.minSeconds > 0 || r.maxSeconds > 0) parts << range(r.minSeconds, r.maxSeconds, T("s"));
    if (r.transcript == 1) parts << T("Mit Sprache");
    if (r.transcript == 0) parts << T("Ohne Transkript");
    if (r.needsDate()) {
        const QString a = r.from.isValid() ? r.from.toString(Qt::ISODate) : QString();
        const QString b = r.to.isValid() ? r.to.toString(Qt::ISODate) : QString();
        parts << (a.isEmpty() ? T("Datei bis %1").arg(b) : b.isEmpty() ? T("Datei ab %1").arg(a) : T("Datei %1–%2").arg(a, b));
    }
    return parts.join(r.any ? T(" oder ") : QStringLiteral(" · "));
}

const QStringList& keys()
{
    static const QStringList k{"match", "words", "kind", "flag", "color", "used", "shape", "min_size",
                               "fps", "duration", "transcript", "date", "bin"};
    return k;
}

QJsonObject toJson(const SmartRules& r)
{
    QJsonObject o;
    if (r.any) o["match"] = "any";
    if (!r.words.trimmed().isEmpty()) o["words"] = r.words.trimmed();
    QJsonArray kinds;
    for (const auto& k : kKinds)
        if (r.kinds & k.kind) kinds << k.id;
    if (!kinds.isEmpty()) o["kind"] = kinds;
    QStringList flags(r.flags.begin(), r.flags.end()), colors(r.colors.begin(), r.colors.end());
    flags.sort();
    colors.sort();
    if (!flags.isEmpty()) o["flag"] = QJsonArray::fromStringList(flags);
    if (!colors.isEmpty()) o["color"] = QJsonArray::fromStringList(colors);
    if (r.used >= 0) o["used"] = r.used == 1;
    for (const auto& s : kShapes)
        if (s.shape == r.shape) o["shape"] = s.id;
    if (r.minSize > 0) o["min_size"] = r.minSize;
    const auto range = [&](const char* key, double min, double max) {
        QJsonObject x;
        if (min > 0) x["min"] = min;
        if (max > 0) x["max"] = max;
        if (!x.isEmpty()) o[key] = x;
    };
    range("fps", r.minFps, r.maxFps);
    range("duration", r.minSeconds, r.maxSeconds);
    if (r.transcript >= 0) o["transcript"] = r.transcript == 1;
    if (r.needsDate()) {
        QJsonObject d;
        if (r.from.isValid()) d["from"] = r.from.toString(Qt::ISODate);
        if (r.to.isValid()) d["to"] = r.to.toString(Qt::ISODate);
        o["date"] = d;
    }
    if (r.bin > 0) o["bin"] = r.bin;
    return o;
}

bool fromJson(const QJsonObject& o, SmartRules* out, bool strict, QString* error)
{
    SmartRules r;
    QString why;
    const auto bad = [&](const QString& w) {
        if (why.isEmpty()) why = w;
    };
    for (auto it = o.begin(); it != o.end(); ++it)
        if (!keys().contains(it.key())) bad(QString("unknown rule '%1' (rules: %2)").arg(it.key(), keys().join(", ")));
    const auto list = [](const QJsonValue& v) {
        QStringList l;
        if (v.isString()) l = v.toString().split(',', Qt::SkipEmptyParts);
        else
            for (const QJsonValue& x : v.toArray()) l << x.toString();
        for (QString& s : l) s = s.trimmed().toLower();
        return l;
    };
    if (o.contains("match")) {
        const QString m = o.value("match").toString();
        if (m != "all" && m != "any") bad("match must be all or any");
        r.any = m == "any";
    }
    r.words = o.value("words").toString().trimmed();
    for (const QString& id : list(o.value("kind"))) {
        const auto* k = std::find_if(std::begin(kKinds), std::end(kKinds), [&](const auto& x) { return id == QLatin1String(x.id); });
        if (k == std::end(kKinds)) bad(QString("kind must be video, audio, image or timeline, got '%1'").arg(id));
        else r.kinds |= k->kind;
    }
    for (const QString& id : list(o.value("flag"))) {
        if (!flagColorInfo(id)) bad(QString("unknown flag '%1'").arg(id));
        else r.flags.insert(id);
    }
    for (const QString& id : list(o.value("color"))) {
        if (id != QLatin1String(PoolFilter::NoColor) && !trackColorInfo(id)) bad(QString("unknown clip color '%1' (or 'none')").arg(id));
        else r.colors.insert(id);
    }
    if (o.contains("used")) {
        if (!o.value("used").isBool()) bad("used must be true or false");
        else r.used = o.value("used").toBool() ? 1 : 0;
    }
    if (o.contains("shape")) {
        const QString id = o.value("shape").toString();
        const auto* s = std::find_if(std::begin(kShapes), std::end(kShapes), [&](const auto& x) { return id == QLatin1String(x.id); });
        if (s == std::end(kShapes)) bad("shape must be landscape, portrait or square");
        else r.shape = s->shape;
    }
    if (o.contains("min_size")) {
        const double v = o.value("min_size").toDouble(-1);
        if (v < 0 || v > 100000) bad("min_size: the picture's shorter side in pixels (e.g. 1080)");
        else r.minSize = int(v);
    }
    const auto range = [&](const char* key, double* min, double* max) {
        if (!o.contains(key)) return;
        const QJsonObject x = o.value(key).toObject();
        if (!o.value(key).isObject() || (!x.contains("min") && !x.contains("max")))
            return bad(QString("%1 must be {min, max}").arg(key));
        for (auto it = x.begin(); it != x.end(); ++it)
            if (it.key() != "min" && it.key() != "max") bad(QString("%1 has min and max, not '%2'").arg(key, it.key()));
        *min = std::max(0.0, x.value("min").toDouble(0));
        *max = std::max(0.0, x.value("max").toDouble(0));
        if (*max > 0 && *min > *max) bad(QString("%1: min is above max").arg(key));
    };
    range("fps", &r.minFps, &r.maxFps);
    range("duration", &r.minSeconds, &r.maxSeconds);
    if (o.contains("transcript")) {
        if (!o.value("transcript").isBool()) bad("transcript must be true or false");
        else r.transcript = o.value("transcript").toBool() ? 1 : 0;
    }
    if (o.contains("date")) {
        const QJsonObject d = o.value("date").toObject();
        r.from = QDate::fromString(d.value("from").toString(), Qt::ISODate);
        r.to = QDate::fromString(d.value("to").toString(), Qt::ISODate);
        if ((d.contains("from") && !r.from.isValid()) || (d.contains("to") && !r.to.isValid()) || (!r.from.isValid() && !r.to.isValid()))
            bad("date must be {from, to} as YYYY-MM-DD");
    }
    if (o.contains("bin")) {
        const double v = o.value("bin").toDouble(-1);
        if (!o.value("bin").isDouble() || v < 0 || v != std::floor(v) || v > 1e9) bad("bin: the bin's id (op smart_bin: its path)");
        else r.bin = int(v);
    }
    if (strict && !why.isEmpty()) {
        if (error) *error = why;
        return false;
    }
    *out = r;
    return true;
}

} // namespace SmartBins
