// SPDX-License-Identifier: AGPL-3.0-only
#include "core/CodeTrust.h"

#include "core/CodeClip.h"
#include "core/CompGraph.h"
#include "core/EffectFolders.h"
#include "core/PathKey.h"
#include "core/Presets.h"
#include "core/ProjectFile.h"
#include "core/Types.h"

#include <QCryptographicHash>
#include <QDate>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QSet>
#include <QSettings>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <shared_mutex>

namespace CodeTrust {

namespace {

// The effect ids and keys of engine/picture/CustomEffects.h (core does not include the engine)
constexpr const char* kFilterId = "ffmpeg_filter";
constexpr const char* kShaderId = "shader";
constexpr const char* kCodeId = "code"; // the script of a code clip (TitleKind::Code)

std::shared_mutex& mutex()
{
    static std::shared_mutex m;
    return m;
}
QSet<QString>& trusted()
{
    static QSet<QString> s;
    return s;
}
// Code seen untrusted in a file opened in this run (admit): never the caller's own, even once the project lost it
QSet<QString>& foreign()
{
    static QSet<QString> s;
    return s;
}

std::atomic<quint64> g_epoch{0};

// Stands in for untrusted code in a frozen timeline (freeze): never trusted, never written by anyone
const QString& frozenMarker()
{
    static const QString m = QStringLiteral("\x01untrusted custom code\x01");
    return m;
}

// The text of an identity (identityOf: \x01 + language + \x01 + text; no language has a \x01 in it)
QString textOf(const QString& id)
{
    const qsizetype end = id.startsWith(QLatin1Char('\x01')) ? id.indexOf(QLatin1Char('\x01'), 1) : -1;
    return end < 0 ? QString() : id.mid(end + 1);
}
QString scriptIdentity(const QString& source) { return identityOf(QString::fromLatin1(kCodeId), source); }

bool identityTrusted(const QString& id);

// The code of the bundled looks (assets/presets, built into the program): schneidi's own, trusted in every file. Read
// without Presets::load, which asks admit()
const QSet<QString>& bundled()
{
    static const QSet<QString> s = [] {
        QSet<QString> out{scriptIdentity(CodeClip::starter())};
        for (const auto& look : EffectFolders::builtinPresets()) {
            QFile f(look.path);
            if (!f.open(QIODevice::ReadOnly)) continue;
            for (const EffectInstance& e : Presets::map(Presets::parse(f.readAll(), look.path, {})).effects)
                for (const Item& it : itemsOf(e)) out << identityOf(it);
        }
        return out;
    }();
    return s;
}

QString recordId(const QString& path)
{
    return QString::fromLatin1(QCryptographicHash::hash(PathKey::of(path).toUtf8(), QCryptographicHash::Sha1).toHex());
}
QString settingsKey(const QString& path) { return QStringLiteral("trust/") + recordId(path); }
// The file of a record (prune: the record key is a hash, the path cannot be read back from it)
QString fileKey(const QString& path) { return QStringLiteral("trustfile/") + recordId(path); }

} // namespace

QVector<Item> itemsOf(const EffectInstance& e)
{
    QVector<Item> out;
    const auto add = [&out](const QString& effect, const QVariant& v, int node) {
        const QString code = v.toString();
        if (!code.trimmed().isEmpty()) out << Item{effect, code, 0, 0, node};
    };
    if (!e.enabled) return out; // switched off: never runs
    if (e.effectId == QLatin1String(kFilterId)) add(e.effectId, e.params.value(QStringLiteral("chain")), 0);
    else if (e.effectId == QLatin1String(kShaderId)) add(e.effectId, e.params.value(QStringLiteral("code")), 0);
    else if (e.effectId == QLatin1String(Comp::kEffectId)) {
        // Node values "n<id>.e_chain" / "n<id>.e_code" of an fx node running that custom effect now (a value left
        // from an effect the node ran before is not run)
        QHash<int, QString> effectOf;
        for (auto it = e.params.cbegin(); it != e.params.cend(); ++it) {
            int id = 0;
            QString key;
            if (CompGraph::splitParamKey(it.key(), &id, &key) && key == QLatin1String("effect")) effectOf[id] = it.value().toString();
        }
        for (auto it = e.params.cbegin(); it != e.params.cend(); ++it) {
            int id = 0;
            QString key;
            if (!CompGraph::splitParamKey(it.key(), &id, &key)) continue;
            if (key == QLatin1String("e_chain") && effectOf.value(id) == QLatin1String(kFilterId))
                add(QString::fromLatin1(kFilterId), it.value(), id);
            else if (key == QLatin1String("e_code") && effectOf.value(id) == QLatin1String(kShaderId))
                add(QString::fromLatin1(kShaderId), it.value(), id);
        }
    }
    return out;
}

QVector<Item> itemsOf(const Clip& c)
{
    QVector<Item> out;
    if (c.isTitle() && c.title.isCode() && !c.title.code.source.trimmed().isEmpty())
        out << Item{QString::fromLatin1(kCodeId), c.title.code.source};
    for (const EffectInstance& e : c.effects) out += itemsOf(e);
    return out;
}

QVector<Item> items(const ProjectData& d)
{
    QVector<Item> out;
    QSet<QString> seen; // the opened timeline is in `timeline` and in `sequences`
    const auto scan = [&](const Timeline& tl, int sequence) {
        for (const auto* tracks : {&tl.video, &tl.audio})
            for (const Track& t : *tracks)
                for (const Clip& c : t.clips)
                    for (Item it : itemsOf(c)) {
                        it.sequence = sequence;
                        it.clip = c.id;
                        const QString key = QStringLiteral("%1|%2|%3|%4").arg(sequence).arg(c.id).arg(it.node).arg(it.effect);
                        if (seen.contains(key)) continue;
                        seen << key;
                        out << it;
                    }
    };
    scan(d.timeline, d.currentSequence);
    for (const Sequence& s : d.sequences)
        if (s.id != d.currentSequence) scan(s.timeline, s.id);
    return out;
}

QStringList codes(const QVector<Item>& items)
{
    QStringList out;
    for (const Item& it : items) out << identityOf(it);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

QStringList codes(const ProjectData& d) { return codes(items(d)); }

QString identityOf(const QString& effect, const QString& code) { return QLatin1Char('\x01') + effect + QLatin1Char('\x01') + code; }
QString identityOf(const Item& it) { return identityOf(it.effect, it.code); }

namespace {
bool identityTrusted(const QString& id)
{
    const QString text = textOf(id);
    if (text == frozenMarker()) return false;
    if (text.trimmed().isEmpty()) return id.isEmpty() || id.count(QLatin1Char('\x01')) >= 2; // no code; else no identity
    if (bundled().contains(id)) return true;
    std::shared_lock lock(mutex());
    return trusted().contains(id);
}
} // namespace

bool isTrusted(const Item& it) { return identityTrusted(identityOf(it)); }
bool isTrusted(const QString& effect, const QString& code) { return identityTrusted(identityOf(effect, code)); }
bool isScriptTrusted(const QString& source) { return identityTrusted(scriptIdentity(source)); }

void trust(const QString& effect, const QString& code) { trust(QStringList{identityOf(effect, code)}); }
void trustScript(const QString& source) { trust(QStringList{scriptIdentity(source)}); }

void trust(const QStringList& codes)
{
    std::unique_lock lock(mutex());
    for (const QString& c : codes)
        if (const QString text = textOf(c); !text.trimmed().isEmpty() && text != frozenMarker()) {
            if (!trusted().contains(c)) ++g_epoch;
            trusted().insert(c);
            foreign().remove(c);
        }
}

quint64 epoch() { return g_epoch.load(); }

namespace {

bool freezeClips(Timeline& tl)
{
    bool changed = false;
    for (auto* tracks : {&tl.video, &tl.audio})
        for (Track& t : *tracks)
            for (Clip& c : t.clips) {
                if (c.isTitle() && c.title.isCode() && !isScriptTrusted(c.title.code.source)) {
                    c.title.code.source = frozenMarker();
                    changed = true;
                }
                for (EffectInstance& e : c.effects)
                    for (const Item& it : itemsOf(e)) {
                        if (isTrusted(it)) continue;
                        const QString key = it.effect == QLatin1String(kShaderId) ? QStringLiteral("code") : QStringLiteral("chain");
                        e.params[it.node ? CompGraph::paramKey(it.node, QLatin1String("e_") + key) : key] = frozenMarker();
                        changed = true;
                    }
            }
    return changed;
}

} // namespace

bool freeze(Timeline& tl)
{
    bool changed = freezeClips(tl);
    if (tl.nested) {
        NestedTimelines nested = *tl.nested;
        bool any = false;
        for (Timeline& n : nested) any |= freezeClips(n);
        if (any) tl.nested = std::make_shared<const NestedTimelines>(std::move(nested));
        changed |= any;
    }
    return changed;
}

bool allTrusted(const QStringList& codes)
{
    return std::all_of(codes.cbegin(), codes.cend(), [](const QString& c) { return identityTrusted(c); });
}

namespace {
QString withoutSpaces(QString s) { return s.removeIf([](QChar c) { return c.isSpace(); }); }

bool identityWritten(const QString& id, const ProjectData& before)
{
    if (identityTrusted(id)) return true;
    const QString bare = withoutSpaces(id); // (an AI sends a text back with a line break more or less)
    const auto same = [&bare](const QString& other) { return withoutSpaces(other) == bare; };
    {
        std::shared_lock lock(mutex());
        if (std::any_of(foreign().cbegin(), foreign().cend(), same)) return false;
    }
    const auto held = codes(before);
    if (std::any_of(held.cbegin(), held.cend(), [&](const QString& c) { return !identityTrusted(c) && same(c); })) return false; // someone else's code sent back unchanged
    trust(QStringList{id});
    return true;
}
} // namespace
bool trustWritten(const QString& effect, const QString& code, const ProjectData& before) { return identityWritten(identityOf(effect, code), before); }
bool trustWrittenScript(const QString& source, const ProjectData& before) { return identityWritten(scriptIdentity(source), before); }

QVector<Item> untrusted(const ProjectData& d)
{
    QVector<Item> out;
    for (const Item& it : items(d))
        if (!isTrusted(it)) out << it;
    return out;
}

QString hashOf(const QStringList& codes)
{
    QStringList sorted = codes;
    std::sort(sorted.begin(), sorted.end());
    QCryptographicHash h(QCryptographicHash::Sha1);
    for (const QString& c : sorted) {
        const QByteArray b = c.toUtf8();
        h.addData(QByteArray::number(b.size()) + ':'); // length first: no two lists give the same bytes
        h.addData(b);
    }
    return QString::fromLatin1(h.result().toHex());
}

namespace {
const QString kRecordVersion = QStringLiteral("2:");
// Is it what a version before 0.30 wrote for these codes: the bare texts of effects (a project's each once)? It knew no
// scripts: with one, no match
bool oldRecordOf(const QString& record, const QStringList& codes)
{
    QStringList texts;
    for (const QString& c : codes) {
        if (c.startsWith(scriptIdentity({}))) return false;
        texts << textOf(c);
    }
    if (record == hashOf(texts)) return true;
    return texts.removeDuplicates() > 0 && record == hashOf(texts);
}
} // namespace

bool remembered(const QString& path, const QStringList& codes)
{
    if (path.isEmpty() || codes.isEmpty()) return false;
    const QString record = QSettings().value(settingsKey(path)).toString();
    return record.startsWith(kRecordVersion) ? record == kRecordVersion + hashOf(codes) : !record.isEmpty() && oldRecordOf(record, codes);
}

namespace {
std::atomic<bool> g_sessionOnly{false};
} // namespace

void setSessionOnly(bool on) { g_sessionOnly = on; }
bool sessionOnly() { return g_sessionOnly; }

void remember(const QString& path, const QStringList& codes)
{
    if (path.isEmpty() || codes.isEmpty() || g_sessionOnly) return;
    QSettings s;
    s.setValue(settingsKey(path), QString(kRecordVersion + hashOf(codes)));
    s.setValue(fileKey(path), QFileInfo(path).absoluteFilePath());
}

void forget(const QString& path)
{
    if (path.isEmpty()) return;
    QSettings s;
    s.remove(settingsKey(path));
    s.remove(fileKey(path));
}

int prune(bool force)
{
    QSettings s;
    const QDate today = QDate::currentDate();
    if (!force && s.value(QStringLiteral("trust_pruned")).toDate() == today) return 0;
    s.setValue(QStringLiteral("trust_pruned"), today);
    s.beginGroup(QStringLiteral("trustfile"));
    const QStringList ids = s.childKeys();
    QStringList gone;
    for (const QString& id : ids)
        if (const QString file = s.value(id).toString(); file.isEmpty() || !QFileInfo::exists(file)) gone << id;
    s.endGroup();
    for (const QString& id : gone) {
        s.remove(QStringLiteral("trust/") + id);
        s.remove(QStringLiteral("trustfile/") + id);
    }
    return int(gone.size());
}

bool admit(const QString& path, const QStringList& codes)
{
    if (codes.isEmpty()) return true;
    const QSet<QString>& own = bundled(); // before the lock
    if (remembered(path, codes)) {
        trust(codes);
        return true;
    }
    std::unique_lock lock(mutex());
    bool all = true;
    for (const QString& c : codes)
        if (!textOf(c).trimmed().isEmpty() && !own.contains(c) && !trusted().contains(c)) {
            foreign().insert(c);
            all = false;
        }
    return all;
}

void trustFile(const QString& path, const QStringList& codes)
{
    trust(codes);
    remember(path, codes);
}

void resetForTests()
{
    std::unique_lock lock(mutex());
    trusted().clear();
    foreign().clear();
}

} // namespace CodeTrust
