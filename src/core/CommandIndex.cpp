// SPDX-License-Identifier: AGPL-3.0-only
#include "core/CommandIndex.h"

#include "core/I18n.h"

#include <QHash>
#include <QRegularExpression>

#include <algorithm>
#include <limits>

namespace CommandIndex {

QString kindId(Kind kind)
{
    switch (kind) {
    case Kind::Action: return QStringLiteral("action");
    case Kind::Toggle: return QStringLiteral("toggle");
    case Kind::Choice: return QStringLiteral("choice");
    case Kind::Number: return QStringLiteral("number");
    case Kind::Text: return QStringLiteral("text");
    case Kind::Page: return QStringLiteral("page");
    case Kind::Tour: return QStringLiteral("tour");
    }
    return {};
}

QString fold(const QString& text)
{
    // Decomposed, without the marks: é -> e, ä -> a; ß -> ss. "ae"/"oe"/"ue" -> a/o/u on both sides, so "Groesse" finds
    // "Größe" (the same rule for the entries and the query keeps both comparable)
    const QString d = text.toLower().normalized(QString::NormalizationForm_KD);
    QString out;
    out.reserve(d.size());
    for (const QChar c : d) {
        if (c.category() == QChar::Mark_NonSpacing) continue;
        if (c == QChar(0x00df)) out += QStringLiteral("ss");
        else out += c;
    }
    out.replace(QStringLiteral("ae"), QStringLiteral("a"));
    out.replace(QStringLiteral("oe"), QStringLiteral("o"));
    out.replace(QStringLiteral("ue"), QStringLiteral("u"));
    return out;
}

namespace {

QStringList words(const QString& text)
{
    static const QRegularExpression split(QStringLiteral("[^\\p{L}\\p{N}]+"));
    return fold(text).split(split, Qt::SkipEmptyParts);
}

// Optimal string alignment distance (Levenshtein with swapped neighbours), stops early above `limit`
int distance(const QString& a, const QString& b, int limit)
{
    const int n = int(a.size()), m = int(b.size());
    if (std::abs(n - m) > limit) return limit + 1;
    QVector<int> prev2(m + 1), prev(m + 1), cur(m + 1);
    for (int j = 0; j <= m; ++j) prev[j] = j;
    for (int i = 1; i <= n; ++i) {
        cur[0] = i;
        int rowMin = cur[0];
        for (int j = 1; j <= m; ++j) {
            const int cost = a[i - 1] == b[j - 1] ? 0 : 1;
            int v = std::min({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + cost});
            if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1]) v = std::min(v, prev2[j - 2] + 1);
            cur[j] = v;
            rowMin = std::min(rowMin, v);
        }
        if (rowMin > limit) return limit + 1;
        std::swap(prev2, prev);
        std::swap(prev, cur);
    }
    return prev[m];
}

// How well one query word matches one word of an entry (0 = not at all)
double wordScore(const QString& q, const QString& w)
{
    if (q == w) return 1.0;
    if (w.startsWith(q)) return q.size() >= 3 ? 0.9 : 0.7;
    if (q.size() >= 3 && w.contains(q)) return 0.7; // inside a compound ("ausgabe" in "tonausgabe")
    if (q.size() < 4) return 0;
    const int allowed = q.size() >= 8 ? 2 : 1;
    if (distance(q, w, allowed) <= allowed) return 0.65;
    // A typo in the start of a longer word ("scrbb" for "scrubbing")
    if (w.size() > q.size() && distance(q, w.left(q.size()), allowed) <= allowed) return 0.55;
    // … or one letter more/less there ("scrubb" -> "scrubben" is a prefix; "skrubben" -> "scrubbing")
    if (w.size() > q.size() + 1 && distance(q, w.left(q.size() + 1), allowed) <= allowed) return 0.5;
    return 0;
}

struct Field {
    QStringList words;
    double weight;
};

QVector<Field> fields(const Entry& e)
{
    QVector<Field> f;
    QStringList name = words(e.name);
    for (const QString& a : e.alt) name += words(a);
    f.append({name, 1.0});
    QString id = e.id;
    f.append({words(id.replace('_', ' ')), 0.85});
    QStringList where = words(e.where);
    for (const QString& a : e.whereAlt) where += words(a);
    for (const QString& k : e.keywords) where += words(k);
    f.append({where, 0.6});
    QStringList choice;
    for (const Choice& c : e.choices) {
        choice += words(c.name);
        for (const QString& a : c.alt) choice += words(a);
    }
    f.append({choice, 0.5});
    return f;
}

double score(const Entry& e, const QStringList& query, const QString& phrase)
{
    if (query.isEmpty()) return 0;
    const QVector<Field> f = fields(e);
    double sum = 0;
    bool inName = false;
    for (const QString& q : query) {
        double best = 0;
        for (int i = 0; i < f.size(); ++i)
            for (const QString& w : f[i].words) {
                const double s = wordScore(q, w) * f[i].weight;
                if (s > best) {
                    best = s;
                    if (i == 0) inName = true;
                }
            }
        if (best <= 0) return 0; // every word has to match something
        sum += best;
    }
    double s = sum / query.size();
    // The whole query as the name's start or inside it: what the user is typing
    const auto phraseIn = [&phrase](const QString& text) {
        const QString t = fold(text);
        return t.startsWith(phrase) ? 2 : t.contains(phrase) ? 1 : 0;
    };
    int best = phraseIn(e.name);
    for (const QString& a : e.alt) best = std::max(best, phraseIn(a));
    if (best == 2) s += 0.3;
    else if (best == 1) s += 0.15;
    if (!inName) s -= 0.05; // only its menu or choices match
    if (!e.enabled) s -= 0.1;
    return s;
}

QVector<Hit> ranked(const QVector<Entry>& entries, const QStringList& query, const QString& phrase, int limit)
{
    QVector<Hit> hits;
    for (int i = 0; i < entries.size(); ++i)
        if (const double s = score(entries[i], query, phrase); s > 0) hits.append({i, s});
    std::stable_sort(hits.begin(), hits.end(), [&entries](const Hit& a, const Hit& b) {
        if (std::abs(a.score - b.score) > 1e-9) return a.score > b.score;
        return entries[a.index].name.size() < entries[b.index].name.size(); // the shorter, more exact name
    });
    if (limit >= 0 && hits.size() > limit) hits.resize(limit);
    return hits;
}

} // namespace

QVector<Hit> search(const QVector<Entry>& entries, const QString& query, int limit)
{
    const QStringList q = words(query);
    return ranked(entries, q, q.join(' '), limit);
}

QVector<Hit> nearest(const QVector<Entry>& entries, const QString& id, int limit)
{
    // Its words ("timeline_scrub_sound" -> timeline, scrub, sound): every one must match … else any of them
    QString spaced = id;
    spaced.replace('_', ' ').replace('-', ' ').replace('.', ' ');
    const QStringList q = words(spaced);
    QVector<Hit> hits = ranked(entries, q, q.join(' '), limit);
    if (!hits.isEmpty() || q.size() < 2) return hits;
    QHash<int, double> best;
    for (const QString& w : q)
        for (const Hit& h : ranked(entries, {w}, w, -1)) best[h.index] = std::max(best.value(h.index), h.score);
    for (auto it = best.cbegin(); it != best.cend(); ++it) hits.append({it.key(), it.value()});
    std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
        return a.score != b.score ? a.score > b.score : a.index < b.index;
    });
    if (hits.size() > limit) hits.resize(limit);
    return hits;
}

int find(const QVector<Entry>& entries, const QString& id)
{
    for (int i = 0; i < entries.size(); ++i)
        if (entries[i].id == id) return i;
    return -1;
}

QString valueText(const Entry& e)
{
    if (e.kind == Kind::Toggle) return e.value == QLatin1String("on") ? T("An") : T("Aus");
    if (e.kind == Kind::Choice) {
        for (const Choice& c : e.choices)
            if (c.value == e.value) return c.name;
        return {};
    }
    return e.value;
}

QString toggleValue(const QString& given, const QString& current)
{
    const QString v = given.trimmed().toLower();
    static const QStringList on{"on", "true", "1", "yes", "an", "ein", "ja", "enable", "enabled", "show"};
    static const QStringList off{"off", "false", "0", "no", "aus", "nein", "disable", "disabled", "hide"};
    if (on.contains(v)) return QStringLiteral("on");
    if (off.contains(v)) return QStringLiteral("off");
    if (v == QLatin1String("toggle") || v == QLatin1String("umschalten"))
        return current == QLatin1String("on") ? QStringLiteral("off") : QStringLiteral("on");
    return {};
}

int choiceIndex(const Entry& e, const QString& given)
{
    const QString g = given.trimmed();
    for (int i = 0; i < e.choices.size(); ++i)
        if (e.choices[i].value == g) return i;
    const QString f = fold(g);
    for (int i = 0; i < e.choices.size(); ++i) {
        if (fold(e.choices[i].name) == f || fold(e.choices[i].value) == f) return i;
        for (const QString& a : e.choices[i].alt)
            if (fold(a) == f) return i;
    }
    bool number = false;
    const int n = g.toInt(&number);
    if (number && n >= 1 && n <= e.choices.size()) return n - 1;
    return -1;
}

QString slug(const QString& text)
{
    // (not fold(): its ae/oe/ue rule is for matching only - "Continue" stays "continue")
    const QString d = text.toLower().normalized(QString::NormalizationForm_KD);
    QString out;
    for (const QChar c : d) {
        if (c.category() == QChar::Mark_NonSpacing) continue;
        if (c.isLetterOrNumber()) out += c;
        else if (!out.isEmpty() && !out.endsWith('_')) out += '_';
    }
    while (out.endsWith('_')) out.chop(1);
    return out;
}

} // namespace CommandIndex
