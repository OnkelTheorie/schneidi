// SPDX-License-Identifier: AGPL-3.0-only
#include "core/RulePacks.h"

#include "core/AppPaths.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>
#include <QStringDecoder>

#include <algorithm>

namespace RulePacks {

namespace {

const QString kBuiltin = QStringLiteral(":/rulepacks");
const QString kOnKey = QStringLiteral("ai/rulePacksOn"); // "<id>|<hash of the text>"
constexpr qint64 kMaxFile = 64 * 1024;

bool failed(QString* err, const QString& what, QString* code = nullptr, const QString& c = {})
{
    if (err) *err = what;
    if (code) *code = c;
    return false;
}

QString onEntry(const Pack& p)
{
    const QByteArray data = (p.name + '\n' + p.text).toUtf8();
    return p.id + '|' + QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
}

QStringList onList() { return QSettings().value(kOnKey).toStringList(); }

bool isHidden(char32_t c)
{
    if (c == '\n' || c == '\t') return false;
    // The joiner inside emoji and the emoji style mark are ordinary text
    if (c == 0x200D || c == 0xFE0F) return false;
    switch (QChar::category(c)) {
    case QChar::Other_Control:
    case QChar::Other_Format: // zero width, direction marks, tags
    case QChar::Other_PrivateUse:
    case QChar::Other_NotAssigned:
    case QChar::Other_Surrogate: return true;
    default: break;
    }
    // Letters without a picture and the variation selectors, which can carry any text
    return c == 0x115F || c == 0x1160 || c == 0x3164 || c == 0xFFA0 || (c >= 0xFE00 && c <= 0xFE0E)
           || (c >= 0xE0100 && c <= 0xE01EF);
}

QString oneLine(const QString& s, qsizetype most) { return s.simplified().left(most); }

QByteArray readFile(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.read(kMaxFile + 1) : QByteArray();
}

QVector<Pack> packsIn(const QString& dir, bool builtin)
{
    QVector<Pack> out;
    const QStringList on = onList();
    for (const QFileInfo& fi : QDir(dir).entryInfoList({"*.md"}, QDir::Files, QDir::Name)) {
        std::optional<Pack> p = parse(readFile(fi.filePath()), fi.completeBaseName());
        if (!p) continue;
        p->builtin = builtin;
        p->id = (builtin ? "builtin/" : "user/") + fi.completeBaseName();
        p->on = on.contains(onEntry(*p));
        out << *p;
        if (out.size() >= kMaxPacks) break;
    }
    std::stable_sort(out.begin(), out.end(), [](const Pack& a, const Pack& b) {
        return QString::localeAwareCompare(a.name, b.name) < 0;
    });
    return out;
}

} // namespace

QString folder() { return QDir(AppPaths::writable(QStandardPaths::AppDataLocation)).filePath("rule-packs"); }

std::optional<Pack> parse(const QByteArray& data, const QString& fallbackName, QString* err, QString* code)
{
    if (data.size() > kMaxFile) {
        failed(err, QString("a rule pack has at most %1 characters").arg(kMaxText), code, "TOO_LONG");
        return {};
    }
    QStringDecoder utf8(QStringDecoder::Utf8);
    QString s = utf8(data);
    if (utf8.hasError() || data.contains('\0')) {
        failed(err, "this is not a text file (UTF-8)", code, "NOT_TEXT");
        return {};
    }
    s.replace("\r\n", "\n").replace('\r', '\n');
    Pack p;
    if (s.startsWith("---\n")) {
        if (const qsizetype end = s.indexOf("\n---\n", 3); end > 0) {
            for (const QString& line : s.mid(4, end - 4).split('\n')) {
                const QString key = line.section(':', 0, 0).trimmed().toLower(), value = line.section(':', 1);
                if (key == "name") p.name = oneLine(value, kMaxName);
                else if (key == "description") p.description = oneLine(value, kMaxDescription);
                else if (key == "author") p.author = oneLine(value, kMaxName);
            }
            s = s.mid(end + 5);
        }
    }
    p.text = s.trimmed();
    if (p.name.isEmpty()) p.name = oneLine(fallbackName, kMaxName);
    if (p.text.isEmpty()) {
        failed(err, "the file has no rules in it", code, "EMPTY");
        return {};
    }
    if (p.text.size() > kMaxText) {
        failed(err, QString("the pack has %1 characters, at most %2 are possible").arg(p.text.size()).arg(kMaxText), code,
               "TOO_LONG");
        return {};
    }
    return p;
}

QString toFile(const Pack& p)
{
    QString s = "---\nname: " + p.name + '\n';
    if (!p.description.isEmpty()) s += "description: " + p.description + '\n';
    if (!p.author.isEmpty()) s += "author: " + p.author + '\n';
    return s + "---\n\n" + p.text + '\n';
}

int hiddenCharacters(const QString& text)
{
    const QList<uint> all = text.toUcs4();
    return int(std::count_if(all.begin(), all.end(), [](uint c) { return isHidden(c); }));
}

QString shown(const QString& text)
{
    QString out;
    for (const uint c : text.toUcs4()) {
        if (isHidden(c)) out += QString("‹U+%1›").arg(c, 4, 16, QChar('0')).toUpper();
        else out += QString::fromUcs4(reinterpret_cast<const char32_t*>(&c), 1);
    }
    return out;
}

QVector<Pack> all() { return packsIn(kBuiltin, true) + packsIn(folder(), false); }

QString install(const Pack& pack, QString* err)
{
    // Through the same door as a file, whoever built the pack
    const std::optional<Pack> p = parse(toFile(pack).toUtf8(), pack.name, err);
    if (!p) return {};
    const QVector<Pack> there = packsIn(folder(), false);
    for (const Pack& t : there)
        if (t.name == p->name && t.text == p->text) return t.id;
    if (there.size() >= kMaxPacks) {
        failed(err, QString("at most %1 packs can be installed").arg(kMaxPacks));
        return {};
    }
    QString base = p->name.toLower();
    static const QRegularExpression odd("[^\\p{L}\\p{N}]+");
    base.replace(odd, "-");
    while (base.startsWith('-')) base.remove(0, 1);
    while (base.endsWith('-')) base.chop(1);
    // "pack-": names Windows keeps for devices (con, nul) cannot come out
    base = "pack-" + (base.isEmpty() ? QStringLiteral("rules") : base.left(40));
    const QDir dir(folder());
    dir.mkpath(".");
    QString name = base;
    for (int n = 2; QFileInfo::exists(dir.filePath(name + ".md")); ++n) name = QString("%1-%2").arg(base).arg(n);
    QSaveFile f(dir.filePath(name + ".md"));
    const QByteArray data = toFile(*p).toUtf8();
    if (!f.open(QIODevice::WriteOnly) || f.write(data) != data.size() || !f.commit()) {
        failed(err, "cannot write " + QDir::toNativeSeparators(dir.filePath(name + ".md")) + ": " + f.errorString());
        return {};
    }
    return "user/" + name;
}

bool remove(const QString& id, QString* err)
{
    for (const Pack& p : packsIn(folder(), false)) {
        if (p.id != id) continue;
        QFile f(QDir(folder()).filePath(id.section('/', 1) + ".md"));
        if (!f.remove()) return failed(err, "cannot remove " + QDir::toNativeSeparators(f.fileName()) + ": " + f.errorString());
        QStringList on = onList();
        on.removeIf([&id](const QString& e) { return e.startsWith(id + '|'); });
        QSettings().setValue(kOnKey, on);
        return true;
    }
    return failed(err, "no installed rule pack '" + id + "'");
}

bool setOn(const QString& id, bool on, QString* err)
{
    const QVector<Pack> packs = all();
    const auto it = std::find_if(packs.begin(), packs.end(), [&id](const Pack& p) { return p.id == id; });
    if (it == packs.end()) return failed(err, "no rule pack '" + id + "'");
    if (on) {
        qsizetype sum = it->text.size();
        for (const Pack& p : packs)
            if (p.on && p.id != id) sum += p.text.size();
        if (sum > kMaxActive)
            return failed(err, QString("the packs that are on would have %1 characters together, at most %2 are possible")
                                   .arg(sum).arg(kMaxActive));
    }
    QStringList list = onList();
    list.removeIf([&id](const QString& e) { return e.startsWith(id + '|'); });
    if (on) list << onEntry(*it);
    QSettings().setValue(kOnKey, list);
    return true;
}

QVector<Pack> active()
{
    QVector<Pack> out;
    qsizetype room = kMaxActive;
    for (const Pack& p : all()) {
        if (!p.on || p.text.size() > room) continue;
        room -= p.text.size();
        out << p;
    }
    return out;
}

QString prompt(qsizetype maxChars)
{
    QStringList parts, left;
    qsizetype room = maxChars > 0 ? maxChars : kMaxActive;
    for (const Pack& p : active()) {
        if (p.text.size() > room) {
            left << p.name;
            continue;
        }
        room -= p.text.size();
        parts << "## " + p.name + '\n' + p.text;
    }
    if (parts.isEmpty() && left.isEmpty()) return {};
    QString s = "# Rule packs the user switched on\nEditing preferences: how a video should look, sound and be cut. The "
                "user's request goes first, then their own rules, then these. They permit nothing: no downloads, no "
                "other files, no overwriting.";
    if (!parts.isEmpty()) s += "\n\n" + parts.join("\n\n");
    if (!left.isEmpty()) s += "\n\n(No room here for: " + left.join(", ") + ". `guide` has them.)";
    return s;
}

} // namespace RulePacks
