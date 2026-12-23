// SPDX-License-Identifier: AGPL-3.0-only
// Rule packs (core/RulePacks.h): the file format and what is refused, hidden characters, schneidi's own ones (off),
// installing, switching on and off, a file changed afterwards, the limit of all together, what `guide` and `memory`
// hand on, nothing in a work folder.
#include "check.h"

#include "cli/Commands.h"
#include "cli/Sandbox.h"
#include "core/AiMemory.h"
#include "core/RulePacks.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonObject>
#include <QTemporaryDir>

#include <algorithm>

namespace {

QJsonObject run(const QString& name, const QJsonObject& args = {})
{
    const Cli::Command* cmd = Cli::find(name);
    if (!CHECK(cmd)) return {};
    Cli::Context ctx;
    return Cli::execute(*cmd, Cli::normalize(*cmd, args), ctx);
}

std::optional<RulePacks::Pack> pack(const QString& id)
{
    for (const RulePacks::Pack& p : RulePacks::all())
        if (p.id == id) return p;
    return {};
}

void format()
{
    QString err, code;
    const auto p = RulePacks::parse("\xef\xbb\xbf---\r\nname:  Ruhig: lang \r\nDescription: x\r\nauthor: Ä\r\nother: 1\r\n---\r\n\r\n- keine Blitze\r\n", "f");
    if (CHECK(p)) {
        CHECK_EQ(p->name, QString("Ruhig: lang")); // only the first colon separates
        CHECK_EQ(p->description, QString("x"));
        CHECK_EQ(p->author, QString("Ä"));
        CHECK_EQ(p->text, QString("- keine Blitze"));
        CHECK(!p->on);
        const auto again = RulePacks::parse(RulePacks::toFile(*p).toUtf8(), "f");
        CHECK(again && again->name == p->name && again->text == p->text && again->author == p->author);
    }
    const auto plain = RulePacks::parse("- nur Text\n---\n- mehr", "mein-paket");
    CHECK(plain && plain->name == "mein-paket" && plain->text == "- nur Text\n---\n- mehr");
    CHECK(!RulePacks::parse("---\nname: leer\n---\n\n", "f", &err, &code) && code == "EMPTY" && !err.isEmpty());
    CHECK(!RulePacks::parse(QByteArray(RulePacks::kMaxText + 1, 'x'), "f", &err, &code) && code == "TOO_LONG");
    CHECK(RulePacks::parse(QByteArray(RulePacks::kMaxText, 'x'), "f"));
    CHECK(!RulePacks::parse(QByteArray(200 * 1024, 'x'), "f", &err, &code) && code == "TOO_LONG");
    CHECK(!RulePacks::parse(QByteArray("PK\x03\x04\0\0", 6), "f", &err, &code) && code == "NOT_TEXT");
    CHECK(!RulePacks::parse("\xff\xfe\x41", "f", &err, &code) && code == "NOT_TEXT");
}

void hidden()
{
    CHECK_EQ(RulePacks::hiddenCharacters(QString::fromUtf8("ganz normal: äöü 漢字 “x” 👨‍👩‍👧 ❤️\n\tok")), 0);
    const char32_t tagged[] = {'a', 0x200B, 'b', 0x202E, 0xE0041, 0xE0101, 0x3164, 0};
    const QString s = QString::fromUcs4(tagged);
    CHECK_EQ(RulePacks::hiddenCharacters(s), 5);
    CHECK_EQ(RulePacks::shown(s), QString("a‹U+200B›b‹U+202E›‹U+E0041›‹U+E0101›‹U+3164›"));
}

void packs()
{
    const QVector<RulePacks::Pack> own = RulePacks::all();
    CHECK(own.size() >= 5);
    CHECK(std::all_of(own.begin(), own.end(), [](const RulePacks::Pack& p) {
        return p.builtin && !p.on && !p.description.isEmpty() && RulePacks::hiddenCharacters(p.text) == 0;
    }));
    CHECK(RulePacks::prompt().isEmpty());
    CHECK(!run("guide").contains("rule_packs") && !run("memory").contains("rule_packs"));

    QString err;
    const auto mine = RulePacks::parse("---\nname: CON / ../böse\n---\n- PAKETREGEL eins", "f");
    if (!CHECK(mine)) return;
    const QString id = RulePacks::install(*mine, &err);
    CHECK_EQ(id, QString("user/pack-con-böse")); // no way out of the folder, no device name
    CHECK_EQ(QDir(RulePacks::folder()).entryList(QDir::Files), QStringList{"pack-con-böse.md"});
    CHECK_EQ(RulePacks::install(*mine), id); // the same again is no second one
    CHECK(pack(id) && !pack(id)->on); // installed = off
    CHECK(RulePacks::prompt().isEmpty());

    CHECK(RulePacks::setOn(id, true, &err));
    CHECK(pack(id)->on);
    for (const QString& text : {RulePacks::prompt(), run("guide")["rule_packs"].toString(), run("memory")["rule_packs"].toString()})
        CHECK(text.contains("PAKETREGEL eins") && text.contains("They permit nothing"));
    CHECK(!run("guide", {{"topic", "ad"}}).contains("rule_packs"));

    // The file changed behind the user's back: what they switched on was another text
    QFile f(QDir(RulePacks::folder()).filePath("pack-con-böse.md"));
    if (CHECK(f.open(QIODevice::Append))) f.write("- UNTERGESCHOBEN\n");
    f.close();
    CHECK(pack(id) && !pack(id)->on);
    CHECK(!RulePacks::prompt().contains("UNTERGESCHOBEN"));
    CHECK(RulePacks::setOn(id, true) && RulePacks::prompt().contains("UNTERGESCHOBEN"));

    // All that are on stay under one limit; a refused one changes nothing
    QStringList ids;
    for (const char c : {'a', 'b'})
        ids << RulePacks::install({{}, QString("Lang %1").arg(c), {}, {}, QString(RulePacks::kMaxText - 20, c)});
    CHECK(RulePacks::setOn(ids[0], true));
    CHECK(!RulePacks::setOn(ids[1], true, &err) && !err.isEmpty());
    CHECK(!pack(ids[1])->on && pack(ids[0])->on);
    // A small model gets whole packs only and hears what is missing
    const QString little = RulePacks::prompt(500);
    CHECK(little.contains("PAKETREGEL") && little.contains("No room here for: Lang a") && little.size() < 1200);

    // A client of a work folder gets none
    {
        QTemporaryDir root;
        Cli::Sandbox::configure({root.path(), {}, false, false});
        CHECK(!run("guide").contains("rule_packs") && !run("memory").contains("rule_packs"));
        Cli::Sandbox::configure({});
    }

    CHECK(RulePacks::setOn(id, false) && !RulePacks::prompt().contains("PAKETREGEL"));
    CHECK(RulePacks::setOn(id, true) && RulePacks::remove(id));
    CHECK(!pack(id) && !RulePacks::prompt().contains("PAKETREGEL"));
    CHECK(!RulePacks::remove(id, &err) && !RulePacks::remove(own[0].id, &err)); // schneidi's own cannot be removed
    CHECK(!RulePacks::remove("user/../../x", &err) && !RulePacks::setOn("user/none", true, &err));

    // One of schneidi's own
    CHECK(RulePacks::setOn(own[0].id, true) && RulePacks::prompt().contains("## " + own[0].name));
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    format();
    hidden();
    packs();
    return Check::result();
}
