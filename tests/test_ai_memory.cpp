// SPDX-License-Identifier: AGPL-3.0-only
// The user's rules and the AI's notes (core/AiMemory.h): files in the app data folder, limits, what a broken or too
// long file does, a note said twice, switched off; the `memory` command, what `guide` hands on, nothing of it in a
// work folder; the prompt part in full and short; the dialog (only what was changed is written).
// AI_MEMORY_SHOT=<folder> saves pictures of the dialog. The chat's side: test_ai_chat.
#include "check.h"

#include "app/AiMemoryDialog.h"
#include "app/Theme.h"
#include "cli/Commands.h"
#include "cli/Sandbox.h"
#include "core/AiMemory.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/ProjectFile.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLayout>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTabWidget>
#include <QSet>
#include <QTemporaryDir>
#include <QTimer>
#include <QUndoStack>

namespace {

QJsonObject run(const QString& name, const QJsonObject& args, QString* code = nullptr)
{
    const Cli::Command* cmd = Cli::find(name);
    if (!CHECK(cmd)) return {};
    Cli::Context ctx;
    try {
        return Cli::execute(*cmd, Cli::normalize(*cmd, args), ctx);
    } catch (const Cli::Error& e) {
        if (code) *code = e.code;
        else if (!CHECK(false)) std::printf("       %s: %s\n", qPrintable(e.code), qPrintable(e.message));
        return {};
    }
}

QString errorOf(const QString& name, const QJsonObject& args)
{
    QString code;
    run(name, args, &code);
    return code;
}

void write(const QString& path, const QByteArray& data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (CHECK(f.open(QIODevice::WriteOnly))) f.write(data);
}

void core()
{
    CHECK(AiMemory::rules().isEmpty());
    CHECK(AiMemory::notes().list.isEmpty() && AiMemory::notes().enabled);
    CHECK(AiMemory::setRules("  - keine Zooms ä\n"));
    CHECK_EQ(AiMemory::rules(), QString("- keine Zooms ä"));
    QString err, code;
    CHECK(!AiMemory::setRules(QString(AiMemory::kMaxRules + 1, 'x'), &err) && !err.isEmpty());
    CHECK_EQ(AiMemory::rules(), QString("- keine Zooms ä")); // refused: the old ones stay
    // A file written elsewhere: BOM and Windows line ends; too long = its start, and that is said
    write(AiMemory::rulesPath(), "\xef\xbb\xbf" "eins\r\nzwei\r\n");
    CHECK_EQ(AiMemory::rules(), QString("eins\nzwei"));
    CHECK(!AiMemory::rulesCut());
    write(AiMemory::rulesPath(), QByteArray(int(AiMemory::kMaxRules) + 500, 'y'));
    CHECK_EQ(AiMemory::rules().size(), AiMemory::kMaxRules);
    CHECK(AiMemory::rulesCut());
    CHECK(AiMemory::prompt().contains("Not everything fits"));
    CHECK(AiMemory::setRules(""));
    CHECK(!QFileInfo::exists(AiMemory::rulesPath()));

    const int a = AiMemory::addNote("  Untertitel\n immer gelb ");
    const int b = AiMemory::addNote("Keine Musik unter Interviews");
    CHECK(a > 0 && b > a);
    CHECK_EQ(AiMemory::notes().list[0].text, QString("Untertitel immer gelb")); // one line
    bool known = false;
    CHECK_EQ(AiMemory::addNote("untertitel IMMER gelb", &err, &code, &known), a);
    CHECK(known);
    CHECK_EQ(AiMemory::addNote("untertitel immer gelb"), a); // also without asking whether it was known
    CHECK_EQ(AiMemory::notes().list.size(), 2);
    CHECK(AiMemory::removeNote(b));
    CHECK(AiMemory::addNote("neu") > b); // an id is never given twice
    CHECK(!AiMemory::removeNote(b, &err, &code));
    CHECK_EQ(code, QString("NOT_FOUND"));
    CHECK_EQ(AiMemory::addNote(QString(AiMemory::kMaxNote + 1, 'x'), &err, &code), 0);
    CHECK_EQ(code, QString("TOO_LONG"));
    while (AiMemory::notes().list.size() < AiMemory::kMaxNotes)
        if (!CHECK(AiMemory::addNote(QString("Notiz %1").arg(AiMemory::notes().lastId)))) return;
    CHECK_EQ(AiMemory::addNote("eine zu viel", &err, &code), 0);
    CHECK_EQ(code, QString("FULL"));

    // A broken file is never overwritten
    write(AiMemory::notesPath(), "{ kaputt");
    CHECK_EQ(AiMemory::addNote("weg damit", &err, &code), 0);
    CHECK_EQ(code, QString("SAVE_FAILED"));
    QFile f(AiMemory::notesPath());
    CHECK(f.open(QIODevice::ReadOnly) && f.readAll() == "{ kaputt");
    f.close();
    QFile::remove(AiMemory::notesPath());

    // Old files (without kind/scope or date) load unchanged and write back without loss
    {
        const QByteArray oldJson = R"({"enabled":true,"lastId":3,"notes":[
            {"id":1,"text":"alte Notiz ohne Datum"},
            {"id":2,"text":"alte Notiz mit Datum","date":"2025-11-10"}
        ]})";
        write(AiMemory::notesPath(), oldJson);
        const AiMemory::Notes loaded = AiMemory::notes();
        if (CHECK_EQ(loaded.list.size(), 2)) {
            CHECK_EQ(loaded.list[0].id, 1);
            CHECK_EQ(loaded.list[0].text, QString("alte Notiz ohne Datum"));
            CHECK(loaded.list[0].kind == AiMemory::Kind::Note);
            CHECK(loaded.list[0].scope.isEmpty());
            CHECK(!loaded.list[0].date.isValid());
            CHECK_EQ(loaded.list[1].date, QDate(2025, 11, 10));
        }
        // Adding another ordinary note writes back old notes without loss (no bogus kind/scope added)
        const int n3 = AiMemory::addNote("dritte Notiz");
        CHECK(n3 > 3);
        QFile rf(AiMemory::notesPath());
        CHECK(rf.open(QIODevice::ReadOnly));
        const QJsonArray arr = QJsonDocument::fromJson(rf.readAll()).object()["notes"].toArray();
        rf.close(); // Windows removes no open file
        if (CHECK_EQ(arr.size(), 3)) {
            CHECK(!arr[0].toObject().contains("kind") && !arr[0].toObject().contains("scope"));
            CHECK_EQ(arr[1].toObject()["date"].toString(), QString("2025-11-10"));
            CHECK(arr[2].toObject()["date"].toString() == QDate::currentDate().toString(Qt::ISODate));
        }
        QFile::remove(AiMemory::notesPath());
    }

    // Kind and scope: adapt switch is OFF by default
    CHECK(!AiMemory::adaptEnabled());
    CHECK_EQ(AiMemory::addNote("Blitze lenken ab; höchstens einer auf dem Höhepunkt", &err, &code, nullptr,
                               AiMemory::Kind::Avoid, "gaming"),
             0);
    CHECK_EQ(code, QString("ADAPT_OFF"));
    CHECK(err.contains("offer", Qt::CaseInsensitive) && err.contains("not", Qt::CaseInsensitive));
    // Ordinary note still works while adapt is OFF
    const int plainId = AiMemory::addNote("Immer 24 fps");
    CHECK(plainId > 0);
    // Turning adapt ON allows saving preferences with kind and scope
    AiMemory::setAdaptEnabled(true);
    CHECK(AiMemory::adaptEnabled());
    const int p1 = AiMemory::addNote("Blitze lenken ab; höchstens einer auf dem Höhepunkt", &err, &code, nullptr,
                                     AiMemory::Kind::Avoid, "  gaming  ");
    CHECK(p1 > plainId);
    const int p2 = AiMemory::addNote("Ruhige Übergänge bei Gesprächen", &err, &code, nullptr, AiMemory::Kind::Likes,
                                     "portrait 9:16");
    CHECK(p2 > p1);
    // Duplicate check considers kind and scope
    bool dup = false;
    CHECK_EQ(AiMemory::addNote("blitze lenken ab; höchstens einer auf dem höhepunkt", &err, &code, &dup,
                               AiMemory::Kind::Avoid, "GAMING"),
             p1);
    CHECK(dup);
    // Overlong scope refused
    CHECK_EQ(AiMemory::addNote("kurz", &err, &code, nullptr, AiMemory::Kind::Likes, QString(AiMemory::kMaxScope + 1, 's')),
             0);
    CHECK_EQ(code, QString("TOO_LONG"));
    // Reload preserves kind, scope and date
    const AiMemory::Notes reloaded = AiMemory::notes();
    if (CHECK_EQ(reloaded.list.size(), 3)) {
        CHECK(reloaded.list[0].kind == AiMemory::Kind::Note && reloaded.list[0].scope.isEmpty());
        CHECK(reloaded.list[1].kind == AiMemory::Kind::Avoid && reloaded.list[1].scope == "gaming");
        CHECK(reloaded.list[2].kind == AiMemory::Kind::Likes && reloaded.list[2].scope == "portrait 9:16");
        CHECK(reloaded.list[1].date.isValid());
    }
    // Change kind and scope
    CHECK(AiMemory::changeNote(p1, "Blitze sparsam, nur auf dem Peak", &err, &code, AiMemory::Kind::Likes, ""));
    CHECK(AiMemory::notes().list[1].kind == AiMemory::Kind::Likes && AiMemory::notes().list[1].scope.isEmpty());
    // Clean up and reset adapt to default OFF
    AiMemory::setAdaptEnabled(false);
    QFile::remove(AiMemory::notesPath());

    // Entries added by hand without an id, or copied with the id of another one: kept at the next change, with ids of
    // their own
    write(AiMemory::notesPath(), R"({"enabled":true,"lastId":1,"notes":[{"id":1,"text":"one"},{"text":"two"},)"
                                 R"({"id":1,"text":"three"},{"id":7,"text":"seven"}]})");
    CHECK(AiMemory::addNote("four", &err, &code) > 0);
    const AiMemory::Notes byHand = AiMemory::notes();
    CHECK_EQ(byHand.list.size(), 5);
    QSet<int> ids;
    for (const AiMemory::Note& n : byHand.list) ids.insert(n.id);
    CHECK_EQ(ids.size(), 5);
    CHECK(ids.contains(1) && ids.contains(7));
    QFile::remove(AiMemory::notesPath());
}

void preferencesSelection()
{
    AiMemory::Notes n;
    n.enabled = true;
    const QDate d1(2026, 1, 1), d2(2026, 1, 5), d3(2026, 1, 10);
    // Mix of ordinary notes, general preferences, and scoped preferences
    n.list << AiMemory::Note{1, "normale Notiz", d3, AiMemory::Kind::Note, {}}
           << AiMemory::Note{2, "alt allgemein", d1, AiMemory::Kind::Avoid, {}}
           << AiMemory::Note{3, "mittel allgemein", d2, AiMemory::Kind::Likes, {}}
           << AiMemory::Note{4, "neu allgemein A", d3, AiMemory::Kind::Likes, {}}
           << AiMemory::Note{5, "neu allgemein B", d3, AiMemory::Kind::Avoid, {}}
           << AiMemory::Note{6, "gaming alt", d1, AiMemory::Kind::Avoid, "gaming"}
           << AiMemory::Note{7, "gaming neu", d2, AiMemory::Kind::Likes, "gaming"}
           << AiMemory::Note{8, "hochformat", d3, AiMemory::Kind::Likes, "portrait 9:16"};

    // Adapt OFF: nothing returned, no scopes leaked
    const AiMemory::PreferenceSelection off = AiMemory::selectPreferences(n, false, "gaming");
    CHECK(off.preferences.isEmpty() && off.availableScopes.isEmpty());

    // Adapt ON, no scope: only general ones (newer before older: id 5, 4, 3, 2), plus available scopes
    const AiMemory::PreferenceSelection gen = AiMemory::selectPreferences(n, true);
    if (CHECK_EQ(gen.preferences.size(), 4)) {
        CHECK_EQ(gen.preferences[0].id, 5);
        CHECK_EQ(gen.preferences[1].id, 4);
        CHECK_EQ(gen.preferences[2].id, 3);
        CHECK_EQ(gen.preferences[3].id, 2);
    }
    CHECK_EQ(gen.availableScopes, QStringList({"gaming", "portrait 9:16"}));
    const QString line = AiMemory::scopesLine(gen.availableScopes);
    CHECK(line.contains("gaming") && line.contains("portrait 9:16") && !line.contains('\n'));

    // Adapt ON, scope "GAMING" (case-insensitive): specific before general, newer before older, max 5
    const AiMemory::PreferenceSelection gam = AiMemory::selectPreferences(n, true, "GAMING");
    if (CHECK_EQ(gam.preferences.size(), 5)) {
        CHECK_EQ(gam.preferences[0].id, 7); // gaming neu
        CHECK_EQ(gam.preferences[1].id, 6); // gaming alt
        CHECK_EQ(gam.preferences[2].id, 5); // neu allgemein B
        CHECK_EQ(gam.preferences[3].id, 4); // neu allgemein A
        CHECK_EQ(gam.preferences[4].id, 3); // mittel allgemein (id 2 dropped by 5-item cap)
    }
    CHECK(gam.cut);

    // 600-char budget: never cut in the middle of a preference
    AiMemory::Notes big;
    big.enabled = true;
    for (int i = 1; i <= 5; ++i)
        big.list << AiMemory::Note{i, QString("P%1 ").arg(i) + QString(210, QChar('a' + i)), d3, AiMemory::Kind::Avoid, {}};
    const AiMemory::PreferenceSelection capped = AiMemory::selectPreferences(big, true);
    CHECK_EQ(capped.preferences.size(), 2); // 2 fit (~460 chars), 3rd would exceed 600 chars
    CHECK(capped.cut);
    qsizetype chars = 0;
    for (int i = 0; i < capped.preferences.size(); ++i) {
        const QString f = AiMemory::formatPreference(capped.preferences[i]);
        chars += (i > 0 ? 1 : 0) + f.size();
        CHECK(f.endsWith(QString(210, QChar('a' + capped.preferences[i].id)))); // whole, never cut in the middle
    }
    CHECK(chars <= AiMemory::kMaxPreferenceChars);

    // Scopes match by words: one shared meaningful word is enough, an exact scope ranks first
    AiMemory::Notes w;
    w.enabled = true;
    w.list << AiMemory::Note{1, "exact", d1, AiMemory::Kind::Likes, "gaming"}
           << AiMemory::Note{2, "partial", d3, AiMemory::Kind::Likes, "gaming/action edits"}
           << AiMemory::Note{3, "talk", d2, AiMemory::Kind::Likes, "talking head"}
           << AiMemory::Note{4, "tall", d2, AiMemory::Kind::Likes, "portrait 9:16"}
           << AiMemory::Note{5, "umlaut", d2, AiMemory::Kind::Likes, QString::fromUtf8("Für Küchen-Videos")};
    const auto ids = [&w](const QString& scope) {
        QVector<int> out;
        for (const AiMemory::Note& m : AiMemory::selectPreferences(w, true, scope).preferences) out << m.id;
        return out;
    };
    CHECK_EQ(ids("Gaming"), QVector<int>({1, 2}));
    CHECK_EQ(ids("action"), QVector<int>({2}));
    CHECK_EQ(ids("talking"), QVector<int>({3}));
    CHECK_EQ(ids(QString::fromUtf8("KÜCHEN")), QVector<int>({5}));
    CHECK_EQ(ids("9:16"), QVector<int>({4}));
    CHECK(ids("landscape 16:9").isEmpty()); // the numbers of a shape count only as the whole shape
    CHECK(ids("video edits for clips only").isEmpty()); // filler words alone match nothing
    CHECK(ids(QString::fromUtf8("für und")).isEmpty());
    const AiMemory::PreferenceSelection some = AiMemory::selectPreferences(w, true, "gaming");
    CHECK(some.scopeMatched);
    const QString others = AiMemory::scopesNote(some, "gaming");
    CHECK(others.contains("talking head") && others.contains("portrait 9:16") && !others.contains("gaming")
          && !others.contains("No preferences"));
}

void prompt()
{
    CHECK(AiMemory::prompt().contains("`memory`")); // nothing kept yet: how to keep a note
    CHECK(AiMemory::setRules("REGEL " + QString(700, 'r')));
    const int old = AiMemory::addNote("ALT " + QString(200, 'a'));
    AiMemory::addNote("NEU " + QString(200, 'n'));
    const QString all = AiMemory::prompt();
    CHECK(all.contains("REGEL") && all.contains("ALT") && all.contains("NEU") && !all.contains("Not everything"));
    CHECK(all.contains(QString("[%1] ALT").arg(old)));
    // Short: rules first, then the newest notes; what is missing is said
    const QString small = AiMemory::prompt(1000);
    CHECK(small.contains("REGEL") && small.contains("NEU") && !small.contains("ALT") && small.contains("Not everything"));
    CHECK(small.size() < 1900); // the frame is small as well
    // Long rules do not push every note out of the short request
    CHECK(AiMemory::setRules("REGEL " + QString(3000, 'r')));
    CHECK(AiMemory::prompt(1000).contains("NEU") && AiMemory::prompt(1000).contains("REGEL"));
    CHECK(AiMemory::setNotesEnabled(false));
    const QString off = AiMemory::prompt();
    CHECK(off.contains("REGEL") && !off.contains("NEU") && !off.contains("`memory`"));
    CHECK(AiMemory::setRules({}));
    CHECK(AiMemory::prompt().isEmpty());
    CHECK(AiMemory::setNotesEnabled(true));
    for (const AiMemory::Note& n : AiMemory::notes().list) CHECK(AiMemory::removeNote(n.id));

    // Criticism-learning instructions in prompt + preferences only when adapt is ON (Finding A)
    AiMemory::setAdaptEnabled(false);
    AiMemory::setAdaptOffered(false);
    {
        // Off + not offered: tell AI to call `memory` add with a kind once and follow the answer (flag set by program)
        const QString offFresh = AiMemory::prompt();
        CHECK(offFresh.contains("`memory`") && offFresh.contains("kind") && offFresh.contains("once"));
        CHECK(!offFresh.contains("Adapt the AI to me") && !offFresh.contains("only this video") && !offFresh.contains("flashes distract"));
    }
    // Regression 3: explicit adapt/offered values passed into prompt() win over QSettings
    {
        AiMemory::setAdaptEnabled(true);
        CHECK(AiMemory::addNote("Override-Vorliebe", nullptr, nullptr, nullptr, AiMemory::Kind::Likes, "") > 0);
        const QString forcedOff = AiMemory::prompt(0, {}, false, true);
        CHECK(!forcedOff.contains("Override-Vorliebe") && !forcedOff.contains("flashes distract"));
        AiMemory::setAdaptEnabled(false);
        const QString forcedOn = AiMemory::prompt(0, {}, true, true);
        CHECK(forcedOn.contains("Override-Vorliebe") && forcedOn.contains("flashes distract"));
        for (const AiMemory::Note& n : AiMemory::notes().list) CHECK(AiMemory::removeNote(n.id));
    }
    AiMemory::setAdaptEnabled(true);
    CHECK(AiMemory::adaptOffered()); // touching the switch marks it offered
    {
        const QString onFull = AiMemory::prompt();
        CHECK(onFull.contains("in future too?") && onFull.contains("only this video") && onFull.contains("something else"));
        CHECK(onFull.contains("flashes distract") && onFull.contains("beats a preference"));
    }
    CHECK(AiMemory::addNote("Warmes Licht bevorzugen", nullptr, nullptr, nullptr, AiMemory::Kind::Likes, "") > 0);
    CHECK(AiMemory::addNote("Blitze lenken ab; höchstens einer auf dem Peak", nullptr, nullptr, nullptr,
                            AiMemory::Kind::Avoid, "gaming") > 0);
    const QString onNoScope = AiMemory::prompt();
    CHECK(onNoScope.contains("Warmes Licht bevorzugen") && !onNoScope.contains("Blitze lenken ab"));
    CHECK(onNoScope.contains("gaming")); // scopes line
    const QString onGaming = AiMemory::prompt(0, "gaming");
    CHECK(onGaming.contains("Blitze lenken ab") && onGaming.contains("Warmes Licht bevorzugen"));
    CHECK(onGaming.indexOf("Blitze lenken ab") < onGaming.indexOf("Warmes Licht bevorzugen")); // specific before general
    AiMemory::setAdaptEnabled(false);
    const QString adaptOff = AiMemory::prompt(0, "gaming");
    CHECK(!adaptOff.contains("Warmes Licht bevorzugen") && !adaptOff.contains("Blitze lenken ab") && !adaptOff.contains("gaming"));
    // Off + already offered: prompt says nothing about preferences
    CHECK(!adaptOff.contains("in future too?") && !adaptOff.contains("Adapt the AI to me") && !adaptOff.contains("flashes distract"));
    for (const AiMemory::Note& n : AiMemory::notes().list) CHECK(AiMemory::removeNote(n.id));
    AiMemory::setAdaptOffered(false);
}

void commands()
{
    CHECK(!run("guide", {}).contains("user_rules") && !run("guide", {}).contains("user_notes"));
    // Really nothing saved: said, so an AI can tell it from "not mentioned"
    CHECK(run("guide", {})["user_note"].toString().contains("none saved"));
    CHECK(AiMemory::setRules("Immer 9:16"));
    const int id = run("memory", {{"action", "add"}, {"text", "Schrift Inter"}})["id"].toInt();
    CHECK(id > 0);
    CHECK(run("memory", {{"action", "add"}, {"text", "schrift inter"}})["known"].toBool());
    QJsonObject o = run("memory", {});
    CHECK_EQ(o["rules"].toString(), QString("Immer 9:16"));
    CHECK_EQ(o["notes"].toArray().size(), 1);
    o = run("guide", {});
    CHECK_EQ(o["user_rules"].toString(), QString("Immer 9:16"));
    CHECK_EQ(o["user_notes"][0]["text"].toString(), QString("Schrift Inter"));
    run("memory", {{"action", "change"}, {"id", id}, {"text", "Schrift Serif"}});
    CHECK_EQ(AiMemory::notes().list[0].text, QString("Schrift Serif"));
    CHECK_EQ(errorOf("memory", {{"action", "add"}}), QString("BAD_ARGUMENT"));
    CHECK_EQ(errorOf("memory", {{"action", "remove"}}), QString("BAD_ARGUMENT"));
    CHECK_EQ(errorOf("memory", {{"action", "remove"}, {"id", 999}}), QString("NOT_FOUND"));
    CHECK_EQ(errorOf("memory", {{"action", "rules"}, {"text", "x"}}), QString("BAD_ARGUMENT")); // rules: never by an AI

    // Suggested rules wait: nothing hands them on as rules, the user's own stay
    CHECK_EQ(errorOf("memory", {{"action", "suggest"}, {"text", "  "}}), QString("BAD_ARGUMENT"));
    CHECK(!run("memory", {}).contains("suggested_rules"));
    run("memory", {{"action", "suggest"}, {"text", "VORSCHLAG-ALT"}});
    CHECK_EQ(errorOf("memory", {{"action", "suggest"}, {"text", QString(AiMemory::kMaxSuggestion + 1, 'x')}}), QString("BAD_ARGUMENT"));
    run("memory", {{"action", "suggest"}, {"text", "# Stil\r\n- VORSCHLAG-NEU\n"}});
    o = run("memory", {});
    CHECK_EQ(o["suggested_rules"].toString(), QString("# Stil\n- VORSCHLAG-NEU"));
    CHECK_EQ(o["rules"].toString(), QString("Immer 9:16"));
    CHECK(!QJsonDocument(run("guide", {})).toJson().contains("VORSCHLAG"));
    CHECK(!AiMemory::prompt().contains("VORSCHLAG"));
    CHECK(run("guide", {{"topic", "style"}})["guide"].toString().contains("`memory` `action:\"suggest\"`"));

    // A client of a work-folder server: not its user's rules and notes, also where it may change the template library
    for (const bool libraryWrites : {false, true}) {
        QTemporaryDir root;
        Cli::Sandbox::configure({root.path(), {}, false, libraryWrites});
        const QJsonObject g = run("guide", {});
        CHECK(!g.contains("user_rules") && !g.contains("user_notes") && !g.contains("user_note"));
        o = run("memory", {});
        CHECK(!o.contains("suggested_rules"));
        CHECK_EQ(errorOf("memory", {{"action", "suggest"}, {"text", "x"}}), QString("READ_ONLY"));
        CHECK(o["rules"].toString().isEmpty() && o["notes"].toArray().isEmpty() && !o.contains("rules_file"));
        CHECK_EQ(errorOf("memory", {{"action", "add"}, {"text", "x"}}), QString("READ_ONLY"));
        CHECK_EQ(errorOf("memory", {{"action", "remove"}, {"id", id}}), QString("READ_ONLY"));
        Cli::Sandbox::configure({});
    }
    CHECK_EQ(AiMemory::notes().list.size(), 1);

    CHECK(AiMemory::setNotesEnabled(false));
    CHECK_EQ(errorOf("memory", {{"action", "add"}, {"text", "x"}}), QString("NOTES_OFF"));
    run("memory", {{"action", "suggest"}, {"text", "ohne Notizen"}}); // the switch is for notes; the user decides on each suggestion
    CHECK_EQ(AiMemory::suggestedRules(), QString("ohne Notizen"));
    CHECK(AiMemory::dropSuggestion("ohne Notizen") && AiMemory::suggestedRules().isEmpty());
    // Notes the AI does not get to see are not its to change either
    CHECK_EQ(errorOf("memory", {{"action", "change"}, {"id", id}, {"text", "x"}}), QString("NOTES_OFF"));
    CHECK_EQ(errorOf("memory", {{"action", "remove"}, {"id", id}}), QString("NOTES_OFF"));
    CHECK_EQ(AiMemory::notes().list.size(), 1);
    CHECK(run("memory", {})["notes"].toArray().isEmpty());
    CHECK(!run("guide", {}).contains("user_notes"));
    CHECK(AiMemory::setNotesEnabled(true));
    run("memory", {{"action", "remove"}, {"id", id}});
    CHECK(AiMemory::notes().list.isEmpty());

    // Learned preferences via `memory` and `guide`
    AiMemory::setAdaptEnabled(false);
    AiMemory::setAdaptOffered(false);
    CHECK(!AiMemory::adaptEnabled() && !AiMemory::adaptOffered());
    // Finding A: off & not offered -> guide tells AI to call `memory` add with a kind once (ADAPT_OFF carries the offer)
    {
        const QJsonObject g = run("guide", {});
        const QByteArray gbytes = QJsonDocument(g).toJson(QJsonDocument::Compact);
        CHECK(gbytes.contains("memory") && gbytes.contains("kind") && !gbytes.contains("Adapt the AI to me") && !gbytes.contains("flashes distract"));
    }
    // Adapt OFF (first time): adding a preference fails with ADAPT_OFF, carries the offer text, and marks offered=true
    {
        QString code, msg;
        const Cli::Command* cmd = Cli::find("memory");
        Cli::Context ctx;
        try {
            Cli::execute(*cmd, Cli::normalize(*cmd, {{"action", "add"}, {"text", "Blitze vermeiden"}, {"kind", "avoid"}, {"scope", "gaming"}}), ctx);
        } catch (const Cli::Error& e) {
            code = e.code;
            msg = e.message;
        }
        CHECK_EQ(code, QString("ADAPT_OFF"));
        CHECK(msg.contains("Adapt the AI to me") && msg.contains("once") && msg.contains("not", Qt::CaseInsensitive));
        CHECK(AiMemory::adaptOffered());
    }
    // Finding A: off & already offered -> guide says nothing about preferences; second ADAPT_OFF says "already offered"
    {
        const QByteArray gbytes = QJsonDocument(run("guide", {})).toJson(QJsonDocument::Compact);
        CHECK(!gbytes.contains("in future too?") && !gbytes.contains("Adapt the AI to me") && !gbytes.contains("flashes distract"));
        QString code, msg;
        const Cli::Command* cmd = Cli::find("memory");
        Cli::Context ctx;
        try {
            Cli::execute(*cmd, Cli::normalize(*cmd, {{"action", "add"}, {"text", "Blitze vermeiden"}, {"kind", "avoid"}}), ctx);
        } catch (const Cli::Error& e) {
            code = e.code;
            msg = e.message;
        }
        CHECK_EQ(code, QString("ADAPT_OFF"));
        CHECK(msg.contains("already offered", Qt::CaseInsensitive) && msg.contains("do not mention", Qt::CaseInsensitive));
    }
    CHECK_EQ(errorOf("memory", {{"action", "add"}, {"text", "x"}, {"kind", "bogus"}}), QString("BAD_ARGUMENT"));
    CHECK_EQ(errorOf("memory", {{"action", "adapt"}}), QString("BAD_ARGUMENT")); // no command turns the switch on
    // Finding 8: scope without a kind is rejected with BAD_ARGUMENT
    CHECK_EQ(errorOf("memory", {{"action", "add"}, {"text", "normale Notiz"}, {"scope", "gaming"}}), QString("BAD_ARGUMENT"));
    // Ordinary note still works while adapt is OFF
    const int plainId = run("memory", {{"action", "add"}, {"text", "Immer 24 fps"}})["id"].toInt();
    CHECK(plainId > 0);
    CHECK_EQ(errorOf("memory", {{"action", "change"}, {"id", plainId}, {"scope", "gaming"}}), QString("BAD_ARGUMENT"));
    // Turning adapt ON lets `memory` save and change preferences with kind & scope, and `guide` carries full criticism text
    AiMemory::setAdaptEnabled(true);
    {
        const QByteArray gbytes = QJsonDocument(run("guide", {})).toJson(QJsonDocument::Compact);
        CHECK(gbytes.contains("in future too?") && gbytes.contains("only this video") && gbytes.contains("something else"));
        CHECK(gbytes.contains("flashes distract") && gbytes.contains("beats a preference"));
    }
    const int prefGen = run("memory", {{"action", "add"}, {"text", "Ruhige Übergänge"}, {"kind", "likes"}})["id"].toInt();
    const int prefGam = run("memory", {{"action", "add"}, {"text", "Blitze lenken ab; höchstens einer auf dem Peak"}, {"kind", "avoid"}, {"scope", "gaming"}})["id"].toInt();
    CHECK(prefGen > plainId && prefGam > prefGen);
    // Change kind and scope via `memory`, and Finding 8: scope-only change on an existing preference without `kind` works
    run("memory", {{"action", "change"}, {"id", prefGam}, {"scope", "portrait 9:16"}});
    CHECK_EQ(AiMemory::notes().list[2].scope, QString("portrait 9:16"));
    {
        const Cli::Command* memCmd = Cli::find("memory");
        QString scopeHelp;
        for (const Cli::Param& p : memCmd->params)
            if (p.name == "scope") scopeHelp = p.help;
        CHECK(scopeHelp.contains("add requires kind") && scopeHelp.contains("change"));
    }
    // `memory` and `guide` without scope: ordinary + general preferences + single scopes line (no scoped preference)
    {
        const QJsonObject m = run("memory", {});
        CHECK(m["adapt_enabled"].toBool());
        CHECK(m["preference_scopes"].toString().contains("portrait 9:16"));
        const QByteArray mjson = QJsonDocument(m["notes"].toArray()).toJson(QJsonDocument::Compact);
        CHECK(mjson.contains("Immer 24 fps") && mjson.contains("Ruhige") && !mjson.contains("Blitze lenken ab"));
        const QJsonObject g = run("guide", {});
        CHECK(g["preference_scopes"].toString().contains("portrait 9:16"));
        const QByteArray gjson = QJsonDocument(g["user_notes"].toArray()).toJson(QJsonDocument::Compact);
        CHECK(gjson.contains("Immer 24 fps") && gjson.contains("Ruhige") && !gjson.contains("Blitze lenken ab"));
    }
    // With scope: specific preference before general, no scopes line
    {
        const QJsonObject m = run("memory", {{"scope", "PORTRAIT 9:16"}});
        CHECK(!m.contains("preference_scopes"));
        const QJsonArray notes = m["notes"].toArray();
        int idxSpec = -1, idxGen = -1;
        for (int i = 0; i < notes.size(); ++i) {
            if (notes[i]["id"].toInt() == prefGam) idxSpec = i;
            if (notes[i]["id"].toInt() == prefGen) idxGen = i;
        }
        CHECK(idxSpec >= 0 && idxGen >= 0 && idxSpec < idxGen);
        const QJsonObject g = run("guide", {{"scope", "portrait 9:16"}});
        CHECK(!g.contains("preference_scopes"));
        const QJsonArray un = g["user_notes"].toArray();
        int gSpec = -1, gGen = -1;
        for (int i = 0; i < un.size(); ++i) {
            if (un[i]["id"].toInt() == prefGam) gSpec = i;
            if (un[i]["id"].toInt() == prefGen) gGen = i;
        }
        CHECK(gSpec >= 0 && gGen >= 0 && gSpec < gGen);
    }
    // Switching adapt OFF hides preferences from `memory` and `guide` and blocks AI edits/removals on them
    AiMemory::setAdaptEnabled(false);
    {
        const QJsonObject m = run("memory", {{"scope", "portrait 9:16"}});
        CHECK(!m["adapt_enabled"].toBool());
        CHECK(!m.contains("preference_scopes"));
        CHECK_EQ(m["notes"].toArray().size(), 1);
        CHECK_EQ(m["notes"][0]["id"].toInt(), plainId);
        const QJsonObject g = run("guide", {{"scope", "portrait 9:16"}});
        CHECK(!g.contains("preference_scopes"));
        CHECK_EQ(g["user_notes"].toArray().size(), 1);
        CHECK_EQ(g["user_notes"][0]["id"].toInt(), plainId);
        CHECK_EQ(errorOf("memory", {{"action", "change"}, {"id", prefGam}, {"text", "anders"}}), QString("ADAPT_OFF"));
        CHECK_EQ(errorOf("memory", {{"action", "change"}, {"id", plainId}, {"text", "anders"}, {"kind", "likes"}}), QString("ADAPT_OFF"));
        CHECK_EQ(errorOf("memory", {{"action", "remove"}, {"id", prefGam}}), QString("ADAPT_OFF"));
        CHECK_EQ(AiMemory::notes().list.size(), 3); // preferences stay in storage
    }
    // Clean up
    for (const AiMemory::Note& n : AiMemory::notes().list) CHECK(AiMemory::removeNote(n.id));
    CHECK(AiMemory::setRules({}));
}

// Findings 2, 4, 7, 8 (core/CLI), 10, B, C
void testReviewCoreAndCli()
{
    // Findings 4 + C + 7: unknown top-level/per-note fields, unrecognized date, and unknown kind survive rewrites;
    // unknown kind never reaches any AI
    {
        const QByteArray futureJson = R"({"version":2,"enabled":true,"lastId":5,"notes":[
            {"id":1,"text":"alte Notiz","date":"circa 2024","source":"manual"},
            {"id":2,"text":"geheime Zukunfts-Vorliebe","date":"2026-12-01","kind":"dislike","scope":"gaming","confidence":0.9},
            {"id":3,"text":"normale mit Bereich","date":"2026-12-02","scope":"interview"}
        ]})";
        write(AiMemory::notesPath(), futureJson);
        const AiMemory::Notes loaded = AiMemory::notes();
        if (CHECK_EQ(loaded.list.size(), 3)) {
            CHECK(loaded.list[1].kind == AiMemory::Kind::Unknown);
            CHECK_EQ(loaded.list[1].rawKind, QString("dislike"));
        }
        // Adapt OFF and ON: unknown kind never goes to prompt, guide, memory, or selectPreferences
        for (const bool adaptOn : {false, true}) {
            AiMemory::setAdaptEnabled(adaptOn);
            CHECK(!AiMemory::prompt(0, "gaming").contains("Zukunfts-Vorliebe"));
            CHECK(!QJsonDocument(run("memory", {{"scope", "gaming"}})).toJson().contains("Zukunfts-Vorliebe"));
            CHECK(!QJsonDocument(run("guide", {{"scope", "gaming"}})).toJson().contains("Zukunfts-Vorliebe"));
            CHECK(AiMemory::selectPreferences("gaming").preferences.isEmpty());
            // AI cannot edit or delete unknown-kind note
            CHECK_EQ(errorOf("memory", {{"action", "change"}, {"id", 2}, {"text", "überschrieben"}}), QString("NOT_FOUND"));
            CHECK_EQ(errorOf("memory", {{"action", "remove"}, {"id", 2}}), QString("NOT_FOUND"));
        }
        // Finding 8: ordinary note that already has a scope in the file is shown WITH its scope in prompt/memory/guide
        CHECK(AiMemory::prompt().contains("interview") && AiMemory::prompt().contains("normale mit Bereich"));
        CHECK(QJsonDocument(run("memory", {})).toJson().contains("interview"));
        // Adding an unrelated note preserves version, source, unrecognized date, confidence, and unknown kind
        CHECK(AiMemory::addNote("noch eine Notiz") > 5);
        QFile rf(AiMemory::notesPath());
        CHECK(rf.open(QIODevice::ReadOnly));
        const QJsonObject root = QJsonDocument::fromJson(rf.readAll()).object();
        rf.close();
        CHECK_EQ(root["version"].toInt(), 2);
        const QJsonArray arr = root["notes"].toArray();
        if (CHECK_EQ(arr.size(), 4)) {
            CHECK_EQ(arr[0].toObject()["date"].toString(), QString("circa 2024"));
            CHECK_EQ(arr[0].toObject()["source"].toString(), QString("manual"));
            CHECK_EQ(arr[1].toObject()["kind"].toString(), QString("dislike"));
            CHECK_EQ(arr[1].toObject()["confidence"].toDouble(), 0.9);
        }
        QFile::remove(AiMemory::notesPath());
    }

    // Finding 2: lock-time AI check refuses updating/removing a preference while adapt is OFF (no TOCTOU window)
    {
        AiMemory::setAdaptEnabled(true);
        const int p = AiMemory::addNote("keine hektischen Schnitte", nullptr, nullptr, nullptr, AiMemory::Kind::Avoid, "gaming");
        CHECK(p > 0);
        AiMemory::setAdaptEnabled(false);
        QString err, code;
        CHECK(!AiMemory::updateNote(p, QString("umgeschrieben"), AiMemory::Kind::Note, QString(), &err, &code, AiMemory::Caller::Ai));
        CHECK_EQ(code, QString("ADAPT_OFF"));
        CHECK(!AiMemory::removeNote(p, &err, &code, AiMemory::Caller::Ai));
        CHECK_EQ(code, QString("ADAPT_OFF"));
        // User caller may still edit and delete while adapt is OFF
        CHECK(AiMemory::updateNote(p, QString("vom Nutzer geändert"), std::nullopt, std::nullopt, &err, &code, AiMemory::Caller::User));
        CHECK(AiMemory::removeNote(p, &err, &code, AiMemory::Caller::User));
        QFile::remove(AiMemory::notesPath());
    }

    // Finding 10: newer = last change (`updated` timestamp), even on the same day with lower id
    {
        AiMemory::setAdaptEnabled(true);
        const int first = AiMemory::addNote("erst normale Notiz");
        QVector<int> others;
        for (int i = 0; i < 5; ++i)
            others << AiMemory::addNote(QString("Vorliebe %1").arg(i), nullptr, nullptr, nullptr, AiMemory::Kind::Likes, "");
        // Convert first (lowest id) into a preference last on the same day -> must rank FIRST, not 6th!
        CHECK(AiMemory::updateNote(first, std::nullopt, AiMemory::Kind::Avoid, QString()));
        const AiMemory::PreferenceSelection sel = AiMemory::selectPreferences();
        if (CHECK_EQ(sel.preferences.size(), 5)) CHECK_EQ(sel.preferences[0].id, first);
        // Editing an older preference moves it to the top too
        CHECK(AiMemory::updateNote(others[0], QString("Vorliebe 0 bearbeitet"), std::nullopt, std::nullopt));
        const AiMemory::PreferenceSelection sel2 = AiMemory::selectPreferences();
        if (CHECK_EQ(sel2.preferences.size(), 5)) CHECK_EQ(sel2.preferences[0].id, others[0]);
        QFile::remove(AiMemory::notesPath());
    }

    // Finding B: unmatched scope (typo) still returns the scopes line in selectPreferences, prompt, memory and guide
    {
        AiMemory::setAdaptEnabled(true);
        CHECK(AiMemory::addNote("Blitze sparsam", nullptr, nullptr, nullptr, AiMemory::Kind::Avoid, "gaming") > 0);
        CHECK(AiMemory::addNote("Große Schrift", nullptr, nullptr, nullptr, AiMemory::Kind::Likes, "portrait 9:16") > 0);
        const AiMemory::PreferenceSelection miss = AiMemory::selectPreferences("gmaing video");
        CHECK(miss.preferences.isEmpty());
        CHECK(!miss.scopeMatched);
        CHECK_EQ(miss.availableScopes, QStringList({"gaming", "portrait 9:16"}));
        const QString pMiss = AiMemory::prompt(0, "gmaing video");
        CHECK(pMiss.contains("gaming") && pMiss.contains("portrait 9:16"));
        const QJsonObject mMiss = run("memory", {{"scope", "gmaing video"}});
        CHECK(mMiss["preference_scopes"].toString().contains("gaming")
              && mMiss["preference_scopes"].toString().contains("portrait 9:16"));
        const QJsonObject gMiss = run("guide", {{"scope", "gmaing video"}});
        CHECK(gMiss["preference_scopes"].toString().contains("gaming")
              && gMiss["preference_scopes"].toString().contains("portrait 9:16"));
        AiMemory::setAdaptEnabled(false);
        AiMemory::setAdaptOffered(false);
        QFile::remove(AiMemory::notesPath());
    }

    // Regression 5: strict weak ordering for mixed legacy + timestamped notes (all 6 permutations of A/B/C agree)
    {
        const AiMemory::Note a{1, "A", QDate(2026, 1, 1), AiMemory::Kind::Likes, {},
                               QDateTime::fromString("2026-01-02T00:10:00.000Z", Qt::ISODateWithMs), {}, {}};
        const AiMemory::Note b{2, "B", QDate(2026, 1, 2), AiMemory::Kind::Likes, {},
                               QDateTime::fromString("2026-01-02T00:05:00.000Z", Qt::ISODateWithMs), {}, {}};
        const AiMemory::Note c{3, "C", QDate(2026, 1, 2), AiMemory::Kind::Likes, {}, QDateTime(), {}, {}};
        const AiMemory::Note d{4, "D", QDate(), AiMemory::Kind::Likes, {}, QDateTime(), {}, {}};
        const AiMemory::Note e{5, "E", QDate(2026, 1, 2), AiMemory::Kind::Likes, {},
                               QDateTime::fromString("2026-01-02T00:05:00.000Z", Qt::ISODateWithMs), {}, {}};
        const QVector<AiMemory::Note> pool{a, b, c, d, e};
        const auto cmp = [](const AiMemory::Note& x, const AiMemory::Note& y) {
            const qint64 kx = AiMemory::recencyKey(x), ky = AiMemory::recencyKey(y);
            return kx != ky ? kx > ky : x.id > y.id;
        };
        for (const AiMemory::Note& x : pool) {
            CHECK(!cmp(x, x)); // irreflexive
            for (const AiMemory::Note& y : pool) {
                if (cmp(x, y)) CHECK(!cmp(y, x)); // asymmetric
                for (const AiMemory::Note& z : pool)
                    if (cmp(x, y) && cmp(y, z)) CHECK(cmp(x, z)); // transitive
            }
        }
        // All 6 permutations of {a, b, c} yield the exact same selected id order
        QVector<AiMemory::Note> perm{a, b, c};
        std::sort(perm.begin(), perm.end(), [](const AiMemory::Note& x, const AiMemory::Note& y) { return x.id < y.id; });
        QVector<int> expected;
        do {
            AiMemory::Notes ns;
            ns.enabled = true;
            ns.list = perm;
            const AiMemory::PreferenceSelection sel = AiMemory::selectPreferences(ns, true);
            QVector<int> ids;
            for (const AiMemory::Note& p : sel.preferences) ids << p.id;
            if (expected.isEmpty()) expected = ids;
            else CHECK_EQ(ids, expected);
        } while (std::next_permutation(perm.begin(), perm.end(),
                                       [](const AiMemory::Note& x, const AiMemory::Note& y) { return x.id < y.id; }));
        CHECK(AiMemory::recencyKey(a) > AiMemory::recencyKey(b));
        CHECK_EQ(AiMemory::recencyKey(d), qint64(0));
    }
}

// Rules of one project: in its file, one undo step, only those written or accepted here reach an AI
void projectRules()
{
    QTemporaryDir dir;
    const QString path = dir.filePath("p.schneidi");
    run("new", {{"project", path}, {"template", "neutral"}});
    CHECK(!run("info", {{"project", path}}).contains("project_rules"));
    const auto save = [&path](const QString& rules) {
        ProjectData d;
        QString err;
        if (!CHECK(ProjectFile::load(path, &d, &err))) return;
        d.aiRules = rules;
        CHECK(ProjectFile::save(d, path, &err));
    };
    save("- fremde Regel");
    QJsonObject o = run("info", {{"project", path}});
    CHECK(!o.contains("project_rules"));
    CHECK(QJsonDocument(o).toJson().contains("not accepted") && !QJsonDocument(o).toJson().contains("fremde Regel"));
    CHECK(AiMemory::projectRules("- fremde Regel").isEmpty());
    CHECK(AiMemory::trustProjectRules("- fremde Regel"));
    CHECK_EQ(run("info", {{"project", path}})["project_rules"].toString(), QString("- fremde Regel"));
    save("- fremde Regel, heimlich geändert"); // another text: asks again
    CHECK(!run("info", {{"project", path}}).contains("project_rules"));
    save("- fremde Regel");
    {
        Cli::Sandbox::configure({dir.path(), {}, false});
        o = run("info", {{"project", path}});
        CHECK(!o.contains("project_rules") && !QJsonDocument(o).toJson().contains("fremde Regel"));
        Cli::Sandbox::configure({});
    }

    save("  \n ");
    CHECK(!QJsonDocument(run("info", {{"project", path}})).toJson().contains("not accepted")); // nothing but spaces: none
    {
        ProjectData d;
        d.aiRules = " mit Rand \n";
        QString err;
        CHECK(ProjectFile::save(d, path, &err) && ProjectFile::load(path, &d, &err));
        CHECK_EQ(d.aiRules, QString("mit Rand")); // as setAiRules keeps it: OK without a change is no undo step
    }

    Project p;
    const int steps = p.undoStack()->count();
    p.setAiRules("  eins ");
    CHECK_EQ(p.aiRules(), QString("eins"));
    p.setAiRules("eins");
    CHECK_EQ(p.undoStack()->count(), steps + 1);
    p.undoStack()->undo();
    CHECK(p.aiRules().isEmpty());
    p.undoStack()->redo();
    CHECK_EQ(p.aiRules(), QString("eins"));

    // The dialog: foreign rules come first, hold only with the tick
    const QString shots = qEnvironmentVariable("AI_MEMORY_SHOT");
    {
        AiMemoryDialog dlg(QString("von wem anders"));
        dlg.show();
        auto* accept = dlg.findChild<QCheckBox*>("ai_project_accept");
        if (!CHECK(accept)) return;
        CHECK(!accept->isChecked() && accept->isVisible());
        if (!shots.isEmpty()) dlg.grab().save(shots + "/ai-memory-foreign.png");
        dlg.accept();
        CHECK(!AiMemory::projectRulesTrusted("von wem anders"));
        CHECK_EQ(dlg.projectRules(), QString("von wem anders")); // stay in the project
    }
    {
        // Changed here = the user's own, ticked; back to what came = foreign again
        AiMemoryDialog dlg(QString("von wem anders"));
        auto* accept = dlg.findChild<QCheckBox*>("ai_project_accept");
        auto* edit = dlg.findChild<QPlainTextEdit*>("ai_project_rules");
        edit->setPlainText("umgeschrieben");
        CHECK(accept->isChecked());
        edit->setPlainText("von wem anders");
        CHECK(!accept->isChecked());
        // Ticked, but the notes cannot be saved: the dialog stays open, after Cancel nothing is accepted
        accept->setChecked(true);
        write(AiMemory::notesPath(), "{ kaputt");
        dlg.findChild<QCheckBox*>("ai_notes_enabled")->setChecked(false);
        dlg.accept();
        CHECK(dlg.result() != int(QDialog::Accepted));
        dlg.reject();
        CHECK(!AiMemory::projectRulesTrusted("von wem anders"));
        QFile::remove(AiMemory::notesPath());
    }
    {
        AiMemoryDialog dlg(QString("von wem anders"));
        dlg.findChild<QCheckBox*>("ai_project_accept")->setChecked(true);
        dlg.accept();
        CHECK(AiMemory::projectRulesTrusted("von wem anders"));
    }
    {
        AiMemoryDialog dlg(QString{});
        CHECK(!dlg.findChild<QCheckBox*>("ai_project_accept"));
        dlg.findChild<QPlainTextEdit*>("ai_project_rules")->setPlainText("selbst geschrieben");
        dlg.reject();
        CHECK(!AiMemory::projectRulesTrusted("selbst geschrieben"));
        dlg.accept();
        CHECK(AiMemory::projectRulesTrusted("selbst geschrieben"));
        CHECK(!dlg.changed()); // the general rules and notes are as they were
    }
}

// What an AI suggests: shown first, only OK decides, foreign project rules are not accepted along with it
void suggestion()
{
    const QString shots = qEnvironmentVariable("AI_MEMORY_SHOT");
    const QString text = "# Stil: schnelle Erklärvideos (aus 3 Videos)\n- Neues Bild alle 0,8–1,5 s\n- Keine Pause über 0,2 s";
    using Result = AiMemoryDialog::Suggestion;
    const auto button = [](AiMemoryDialog& d, const char* name) { return d.findChild<QPushButton*>(name); };
    CHECK(AiMemory::setRules("alte Regel"));
    {
        AiMemoryDialog none(QString{});
        CHECK(!button(none, "ai_suggestion_take"));
    }
    CHECK(AiMemory::suggestRules(text));
    {
        // Taken, then Cancel: still waits
        AiMemoryDialog dlg(QString{});
        dlg.show();
        if (!CHECK(button(dlg, "ai_suggestion_take"))) return;
        CHECK_EQ(dlg.findChild<QPlainTextEdit*>("ai_suggestion_text")->toPlainText(), text);
        if (!shots.isEmpty()) dlg.grab().save(shots + "/ai-memory-suggestion.png");
        button(dlg, "ai_suggestion_take")->click();
        CHECK(!dlg.findChild<QWidget*>("ai_suggestion")->isVisible());
        dlg.reject();
        CHECK_EQ(AiMemory::rules(), QString("alte Regel"));
        CHECK_EQ(AiMemory::suggestedRules(), text);
    }
    {
        // Left alone: OK keeps it waiting
        AiMemoryDialog dlg;
        dlg.accept();
        CHECK(dlg.suggestion() == Result::None && AiMemory::suggestedRules() == text);
    }
    {
        AiMemoryDialog dlg(QString{});
        button(dlg, "ai_suggestion_take")->click();
        dlg.accept();
        CHECK(dlg.suggestion() == Result::Taken && dlg.changed());
        CHECK_EQ(AiMemory::rules(), "alte Regel\n\n" + text);
        CHECK(dlg.projectRules().isEmpty());
        CHECK(AiMemory::suggestedRules().isEmpty());
    }
    CHECK(AiMemory::suggestRules(text));
    {
        // Foreign project rules not accepted: the suggestion goes to the general ones, also when it is edited then
        AiMemoryDialog dlg(QString("von ganz wem anders"));
        auto* accept = dlg.findChild<QCheckBox*>("ai_project_accept");
        button(dlg, "ai_suggestion_take")->click();
        auto* general = dlg.findChild<QPlainTextEdit*>("ai_rules");
        CHECK(general->toPlainText().endsWith(text) && general->isVisibleTo(&dlg));
        general->appendPlainText("- nachbearbeitet");
        CHECK(!accept->isChecked());
        CHECK_EQ(dlg.projectRules(), QString("von ganz wem anders"));
        // One that came while the dialog was open waits for the next time
        CHECK(AiMemory::suggestRules("neuer Vorschlag"));
        dlg.accept();
        CHECK(!AiMemory::projectRulesTrusted(dlg.projectRules()));
        CHECK_EQ(AiMemory::suggestedRules(), QString("neuer Vorschlag"));
    }
    {
        // Accepted first: then into the project's
        AiMemoryDialog dlg(QString("von ganz wem anders"));
        dlg.findChild<QCheckBox*>("ai_project_accept")->setChecked(true);
        button(dlg, "ai_suggestion_take")->click();
        CHECK_EQ(dlg.projectRules(), QString("von ganz wem anders\n\nneuer Vorschlag"));
        CHECK(dlg.findChild<QCheckBox*>("ai_project_accept")->isChecked());
        // Taken back with Ctrl+Z: it is offered again and still waits after OK
        dlg.findChild<QPlainTextEdit*>("ai_project_rules")->undo();
        CHECK_EQ(dlg.projectRules(), QString("von ganz wem anders"));
        CHECK(!dlg.findChild<QWidget*>("ai_suggestion")->isHidden());
        dlg.accept();
        CHECK(dlg.suggestion() == Result::None);
        CHECK_EQ(AiMemory::suggestedRules(), QString("neuer Vorschlag"));
    }
    {
        AiMemoryDialog dlg;
        button(dlg, "ai_suggestion_discard")->click();
        CHECK_EQ(AiMemory::suggestedRules(), QString("neuer Vorschlag")); // nothing before OK
        dlg.accept();
        CHECK(dlg.suggestion() == Result::Discarded && !dlg.changed());
        CHECK(AiMemory::suggestedRules().isEmpty());
        CHECK(!AiMemory::rules().contains("neuer Vorschlag"));
    }
}

void dialog()
{
    const QString shots = qEnvironmentVariable("AI_MEMORY_SHOT");
    CHECK(AiMemory::setRules("alte Regel"));
    {
        AiMemoryDialog empty;
        empty.show();
        CHECK(!empty.findChild<QListWidget*>("ai_notes")->isVisible());
        if (!shots.isEmpty()) empty.grab().save(shots + "/ai-memory-empty.png");
    }
    const int a = AiMemory::addNote("Untertitel immer gelb, höchstens vier Wörter auf einmal");
    const int b = AiMemory::addNote("Keine Musik unter Interviews");
    const int c = AiMemory::addNote("Am Ende das Logo, zwei Sekunden");
    AiMemoryDialog dlg;
    dlg.show();
    auto* rules = dlg.findChild<QPlainTextEdit*>("ai_rules");
    auto* list = dlg.findChild<QListWidget*>("ai_notes");
    auto* del = dlg.findChild<QPushButton*>("ai_notes_delete");
    CHECK_EQ(rules->toPlainText(), QString("alte Regel"));
    CHECK_EQ(list->count(), 3);
    CHECK(!del->isEnabled());
    // Too long: OK waits
    rules->setPlainText(QString(AiMemory::kMaxRules + 1, 'x'));
    QPushButton* ok = nullptr;
    for (QPushButton* p : dlg.findChildren<QPushButton*>())
        if (p->isDefault()) ok = p;
    if (CHECK(ok)) CHECK(!ok->isEnabled());
    QTemporaryDir dir;
    write(dir.filePath("regeln.md"), "# Stil\n- Schnitt auf den Takt\n- Keine Zooms auf Gesichter\n");
    CHECK(dlg.loadRules(dir.filePath("regeln.md")));
    CHECK(!dlg.loadRules(dir.filePath("gibtsnicht.md")));
    CHECK(rules->toPlainText().startsWith("# Stil"));
    CHECK(ok && ok->isEnabled());
    CHECK(dlg.loadRules(dir.filePath("regeln.md")));
    if (!shots.isEmpty()) dlg.grab().save(shots + "/ai-memory.png");
    list->item(1)->setSelected(true);
    CHECK(del->isEnabled());
    del->click();
    CHECK_EQ(list->count(), 2);
    list->item(1)->setText("Am Ende das Logo, drei Sekunden");
    CHECK_EQ(AiMemory::notes().list.size(), 3); // nothing before OK
    const int d = AiMemory::addNote("von einer KI, während der Dialog offen ist");
    CHECK(AiMemory::removeNote(a)); // and one it took back meanwhile: no error
    list->item(0)->setText("geändert, aber schon weg");
    dlg.accept();
    CHECK_EQ(dlg.result(), int(QDialog::Accepted));
    CHECK(dlg.changed());
    CHECK(AiMemory::rules().startsWith("# Stil"));
    const QVector<AiMemory::Note> now = AiMemory::notes().list;
    if (CHECK_EQ(now.size(), 2)) {
        CHECK_EQ(now[0].id, c);
        CHECK_EQ(now[0].text, QString("Am Ende das Logo, drei Sekunden"));
        CHECK_EQ(now[1].id, d);
    }
    CHECK(b > 0);
    AiMemoryDialog same;
    same.accept();
    CHECK(!same.changed());
    // A note too long: nothing at all is written, Cancel leaves everything as it was
    {
        AiMemoryDialog bad;
        bad.show();
        bad.findChild<QPlainTextEdit*>("ai_rules")->setPlainText("andere Regel");
        auto* l = bad.findChild<QListWidget*>("ai_notes");
        l->item(1)->setText(QString(AiMemory::kMaxNote + 1, 'x'));
        delete l->takeItem(0);
        bad.accept();
        CHECK(bad.isVisible() && !bad.changed());
        CHECK(bad.findChild<QLabel*>("ai_memory_message")->isVisible());
        CHECK(AiMemory::rules().startsWith("# Stil"));
        CHECK_EQ(AiMemory::notes().list.size(), 2);
    }
    // Rules written elsewhere and too long: all of it is shown and nothing is cut off; the notes can still be saved
    {
        const QByteArray longText = QByteArray(int(AiMemory::kMaxRules), 'y') + "\nENDE";
        write(AiMemory::rulesPath(), longText);
        AiMemoryDialog big;
        auto* edit = big.findChild<QPlainTextEdit*>("ai_rules");
        CHECK(edit->toPlainText().endsWith("ENDE"));
        auto* okButton = big.findChild<QPushButton*>("ai_memory_ok");
        if (!CHECK(okButton)) return;
        CHECK(okButton->isEnabled());
        edit->appendPlainText("mehr");
        CHECK(!okButton->isEnabled());
        edit->setPlainText(QString::fromUtf8(longText));
        big.accept();
        QFile f(AiMemory::rulesPath());
        CHECK(f.open(QIODevice::ReadOnly) && f.readAll() == longText);
    }
    AiMemoryDialog off;
    off.findChild<QCheckBox*>("ai_notes_enabled")->setChecked(false);
    off.accept();
    CHECK(!AiMemory::notes().enabled);
    CHECK_EQ(AiMemory::notes().list.size(), 2); // switched off, not deleted

    // Preferences in the dialog: kind & scope shown and editable even when adapt is OFF, delete-all-preferences with
    // confirmation, and layout usable at 360 px width
    CHECK(AiMemory::setNotesEnabled(true));
    for (const AiMemory::Note& n : AiMemory::notes().list) CHECK(AiMemory::removeNote(n.id));
    CHECK(AiMemory::setRules("kurze Regel"));
    const int ordId = AiMemory::addNote("Normale Notiz bleibt");
    AiMemory::setAdaptEnabled(true);
    const int prefA = AiMemory::addNote("Blitze lenken ab; höchstens einer auf dem Peak", nullptr, nullptr, nullptr,
                                        AiMemory::Kind::Avoid, "gaming");
    const int prefB = AiMemory::addNote("Warmes Licht bevorzugen", nullptr, nullptr, nullptr, AiMemory::Kind::Likes, "");
    CHECK(ordId > 0 && prefA > 0 && prefB > 0);
    // Turn adapt OFF: list stays visible, editable and deletable in the dialog
    AiMemory::setAdaptEnabled(false);
    {
        AiMemoryDialog dlg(QString("Projektregel"));
        dlg.resize(360, 640);
        dlg.show();
        QApplication::processEvents();
        // 360 px width check
        CHECK(dlg.minimumSizeHint().width() <= 360);
        CHECK(dlg.width() <= 360);
        for (QWidget* w : dlg.findChildren<QWidget*>()) {
            if (!w->isVisibleTo(&dlg)) continue;
            const int r = w->mapTo(&dlg, QPoint(w->width(), 0)).x();
            if (!CHECK(r <= dlg.width() + 1))
                std::printf("       overflow at 360px: %s (%s) right=%d dlg=%d\n", w->metaObject()->className(),
                            qPrintable(w->objectName()), r, dlg.width());
        }
        auto* l = dlg.findChild<QListWidget*>("ai_notes");
        auto* kindBox = dlg.findChild<QComboBox*>("ai_note_kind");
        auto* scopeEdit = dlg.findChild<QLineEdit*>("ai_note_scope");
        auto* clearBtn = dlg.findChild<QPushButton*>("ai_notes_clear_preferences");
        if (!CHECK(l && kindBox && scopeEdit && clearBtn)) return;
        CHECK_EQ(l->count(), 3);
        CHECK(!kindBox->isEnabled() && !scopeEdit->isEnabled());
        CHECK(clearBtn->isVisible() && clearBtn->isEnabled());
        // Select prefA (row 1): kind and scope shown and editable
        l->setCurrentRow(1);
        l->item(1)->setSelected(true);
        CHECK(kindBox->isEnabled() && scopeEdit->isEnabled());
        CHECK_EQ(kindBox->currentData().toInt(), int(AiMemory::Kind::Avoid));
        CHECK_EQ(scopeEdit->text(), QString("gaming"));
        CHECK(l->item(1)->toolTip().contains("gaming"));
        kindBox->setCurrentIndex(kindBox->findData(int(AiMemory::Kind::Likes)));
        scopeEdit->setText("portrait 9:16");
        // Nothing persisted before OK
        CHECK(AiMemory::notes().list[1].kind == AiMemory::Kind::Avoid && AiMemory::notes().list[1].scope == "gaming");
        dlg.accept();
        CHECK(dlg.changed());
        const QVector<AiMemory::Note> after = AiMemory::notes().list;
        if (CHECK_EQ(after.size(), 3)) {
            CHECK(after[1].kind == AiMemory::Kind::Likes);
            CHECK_EQ(after[1].scope, QString("portrait 9:16"));
        }
    }
    // Delete all learned preferences: asks first (No keeps them; Yes removes only preferences; Cancel undoes)
    {
        AiMemoryDialog dlg;
        dlg.show();
        auto* l = dlg.findChild<QListWidget*>("ai_notes");
        auto* clearBtn = dlg.findChild<QPushButton*>("ai_notes_clear_preferences");
        if (!CHECK(l && clearBtn)) return;
        bool asked = false;
        QTimer::singleShot(0, &dlg, [&] {
            if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                asked = true;
                box->button(QMessageBox::No)->click();
            }
        });
        clearBtn->click();
        CHECK(asked);
        CHECK_EQ(l->count(), 3); // No kept all
        asked = false;
        QTimer::singleShot(0, &dlg, [&] {
            if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                asked = true;
                box->button(QMessageBox::Yes)->click();
            }
        });
        clearBtn->click();
        CHECK(asked);
        CHECK_EQ(l->count(), 1); // only ordinary note remains
        CHECK_EQ(l->item(0)->text(), QString("Normale Notiz bleibt"));
        CHECK(!clearBtn->isEnabled());
        dlg.reject(); // Cancel keeps all 3 on disk
        CHECK_EQ(AiMemory::notes().list.size(), 3);
    }
    {
        AiMemoryDialog dlg;
        dlg.show();
        auto* clearBtn = dlg.findChild<QPushButton*>("ai_notes_clear_preferences");
        QTimer::singleShot(0, &dlg, [&] {
            if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget()))
                box->button(QMessageBox::Yes)->click();
        });
        clearBtn->click();
        dlg.accept();
        CHECK(dlg.changed());
        const QVector<AiMemory::Note> left = AiMemory::notes().list;
        if (CHECK_EQ(left.size(), 1)) CHECK_EQ(left[0].id, ordId);
    }
    // Suggestion banner + 360 px width check
    CHECK(AiMemory::suggestRules("# Stil\n- Kurz"));
    {
        AiMemoryDialog dlg(QString{});
        dlg.resize(360, 680);
        dlg.show();
        QApplication::processEvents();
        CHECK(dlg.minimumSizeHint().width() <= 360);
        CHECK(dlg.width() <= 360);
    }
    CHECK(AiMemory::dropSuggestion("# Stil\n- Kurz"));
    // English translations present for the new dialog labels
    CHECK_EQ(I18n::translate("en", "Mag ich"), QString("Like"));
    CHECK_EQ(I18n::translate("en", "Vermeiden"), QString("Avoid"));
    CHECK_EQ(I18n::translate("en", "Vorlieben löschen…"), QString("Delete preferences…"));
}

// Findings 4+C (dialog), 5, 6, 8 (dialog)
void testReviewDialog()
{
    for (const AiMemory::Note& n : AiMemory::notes().list) CHECK(AiMemory::removeNote(n.id));
    CHECK(AiMemory::setNotesEnabled(true));
    CHECK(AiMemory::setRules("Regel vorher"));

    // Findings 4+C & 8 (dialog): unknown kind shown non-editable and deletable; scope disabled for ordinary notes
    {
        const QByteArray json = R"({"enabled":true,"lastId":3,"notes":[
            {"id":1,"text":"normale Notiz","date":"2026-12-01"},
            {"id":2,"text":"mag warme Farben","date":"2026-12-01","kind":"likes","scope":"gaming"},
            {"id":3,"text":"Zukunfts-Eintrag","date":"2026-12-01","kind":"dislike","scope":"vlog","extra":42}
        ]})";
        write(AiMemory::notesPath(), json);
        AiMemoryDialog dlg;
        dlg.show();
        auto* l = dlg.findChild<QListWidget*>("ai_notes");
        auto* kindBox = dlg.findChild<QComboBox*>("ai_note_kind");
        auto* scopeEdit = dlg.findChild<QLineEdit*>("ai_note_scope");
        auto* delBtn = dlg.findChild<QPushButton*>("ai_notes_delete");
        auto* clearBtn = dlg.findChild<QPushButton*>("ai_notes_clear_preferences");
        if (!CHECK(l && kindBox && scopeEdit && delBtn && clearBtn)) return;
        CHECK_EQ(l->count(), 3);
        // Row 0: ordinary note -> kind editable, scope DISABLED (Finding 8)
        l->clearSelection();
        l->setCurrentRow(0);
        l->item(0)->setSelected(true);
        CHECK(kindBox->isEnabled() && !scopeEdit->isEnabled());
        // Row 1: preference -> kind and scope ENABLED; switching to Note disables & clears scope
        l->clearSelection();
        l->setCurrentRow(1);
        l->item(1)->setSelected(true);
        CHECK(kindBox->isEnabled() && scopeEdit->isEnabled());
        kindBox->setCurrentIndex(kindBox->findData(int(AiMemory::Kind::Note)));
        CHECK(!scopeEdit->isEnabled() && scopeEdit->text().isEmpty());
        kindBox->setCurrentIndex(kindBox->findData(int(AiMemory::Kind::Likes)));
        CHECK(scopeEdit->isEnabled());
        // Row 2: unknown kind -> kind shows "dislike" and is NOT editable, scope disabled, delete enabled
        l->clearSelection();
        l->setCurrentRow(2);
        l->item(2)->setSelected(true);
        CHECK(!kindBox->isEnabled() && kindBox->currentText() == "dislike");
        CHECK(!scopeEdit->isEnabled());
        CHECK(delBtn->isEnabled());
        // Clear preferences deletes only row 1 (likes), leaving ordinary (0) and unknown-kind (2)
        QTimer::singleShot(0, &dlg, [&] {
            if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget()))
                box->button(QMessageBox::Yes)->click();
        });
        clearBtn->click();
        CHECK_EQ(l->count(), 2);
        dlg.accept();
        const QVector<AiMemory::Note> after = AiMemory::notes().list;
        if (CHECK_EQ(after.size(), 2)) {
            CHECK_EQ(after[0].id, 1);
            CHECK_EQ(after[1].id, 3);
            CHECK(after[1].kind == AiMemory::Kind::Unknown && after[1].rawKind == "dislike");
            CHECK_EQ(after[1].raw["extra"].toInt(), 42);
        }
        // Unknown-kind note can be deleted explicitly by the user
        AiMemoryDialog dlg2;
        dlg2.show();
        auto* l2 = dlg2.findChild<QListWidget*>("ai_notes");
        if (CHECK_EQ(l2->count(), 2)) {
            l2->setCurrentRow(1);
            l2->item(1)->setSelected(true);
            dlg2.findChild<QPushButton*>("ai_notes_delete")->click();
            dlg2.accept();
            CHECK_EQ(AiMemory::notes().list.size(), 1);
        }
        QFile::remove(AiMemory::notesPath());
    }

    // Finding 5: per-field merge on concurrent edit + conditional delete-all-preferences
    {
        AiMemory::setAdaptEnabled(true);
        const int p1 = AiMemory::addNote("alter Text", nullptr, nullptr, nullptr, AiMemory::Kind::Avoid, "gaming");
        const int p2 = AiMemory::addNote("zweite Vorliebe", nullptr, nullptr, nullptr, AiMemory::Kind::Likes, "");
        CHECK(p1 > 0 && p2 > 0);
        // 5a: A edits only p1's scope while B concurrently edits p1's text -> both survive
        {
            AiMemoryDialog dlgA;
            dlgA.show();
            auto* l = dlgA.findChild<QListWidget*>("ai_notes");
            auto* scopeEdit = dlgA.findChild<QLineEdit*>("ai_note_scope");
            CHECK(AiMemory::updateNote(p1, QString("neuer Text von B"), std::nullopt, std::nullopt));
            l->setCurrentRow(0);
            l->item(0)->setSelected(true);
            scopeEdit->setText("portrait 9:16");
            dlgA.accept();
            const AiMemory::Notes now = AiMemory::notes();
            if (CHECK_EQ(now.list.size(), 2)) {
                CHECK_EQ(now.list[0].text, QString("neuer Text von B"));
                CHECK_EQ(now.list[0].scope, QString("portrait 9:16"));
            }
        }
        // 5b: B turns p2 into an ordinary note while A is open; A clicks Delete preferences + OK -> p2 survives, p1 goes
        {
            AiMemoryDialog dlgA;
            dlgA.show();
            CHECK(AiMemory::updateNote(p2, std::nullopt, AiMemory::Kind::Note, QString()));
            QTimer::singleShot(0, &dlgA, [&] {
                if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget()))
                    box->button(QMessageBox::Yes)->click();
            });
            dlgA.findChild<QPushButton*>("ai_notes_clear_preferences")->click();
            dlgA.accept();
            const AiMemory::Notes now = AiMemory::notes();
            if (CHECK_EQ(now.list.size(), 1)) {
                CHECK_EQ(now.list[0].id, p2);
                CHECK(now.list[0].isOrdinary());
            }
        }
        AiMemory::setAdaptEnabled(false);
        AiMemory::setAdaptOffered(false);
        QFile::remove(AiMemory::notesPath());
    }

    // Finding 6: unchanged long note (>300 chars) succeeds when editing scope; failed OK leaves rules untouched on Cancel
    {
        const QString longText = "LANG " + QString(AiMemory::kMaxNote, 'z');
        const QJsonObject root{
            {"enabled", true},
            {"lastId", 2},
            {"notes", QJsonArray{QJsonObject{{"id", 1}, {"text", longText}, {"date", "2026-12-01"}, {"kind", "avoid"}, {"scope", "gaming"}},
                                 QJsonObject{{"id", 2}, {"text", "kurze Notiz"}, {"date", "2026-12-01"}}}}};
        write(AiMemory::notesPath(), QJsonDocument(root).toJson());
        CHECK(AiMemory::setRules("Regel vorher"));
        // 6a: edit scope of unchanged 305-char note + edit rules -> succeeds!
        {
            AiMemoryDialog dlg;
            dlg.show();
            dlg.findChild<QPlainTextEdit*>("ai_rules")->setPlainText("Regel neu");
            auto* l = dlg.findChild<QListWidget*>("ai_notes");
            l->setCurrentRow(0);
            l->item(0)->setSelected(true);
            dlg.findChild<QLineEdit*>("ai_note_scope")->setText("portrait 9:16");
            dlg.accept();
            CHECK_EQ(dlg.result(), int(QDialog::Accepted));
            CHECK_EQ(AiMemory::rules(), QString("Regel neu"));
            CHECK_EQ(AiMemory::notes().list[0].text, longText);
            CHECK_EQ(AiMemory::notes().list[0].scope, QString("portrait 9:16"));
        }
        // 6b / Regression 2: rules are written before notes; if saving rules fails (directory at ai-rules.md),
        // deleted notes remain intact after Cancel
        {
            AiMemoryDialog dlg;
            dlg.show();
            dlg.findChild<QPlainTextEdit*>("ai_rules")->setPlainText("Regel verloren");
            auto* l = dlg.findChild<QListWidget*>("ai_notes");
            l->setCurrentRow(1);
            l->item(1)->setSelected(true);
            dlg.findChild<QPushButton*>("ai_notes_delete")->click();
            QFile::remove(AiMemory::rulesPath());
            CHECK(QDir().mkdir(AiMemory::rulesPath()));
            dlg.accept();
            CHECK(dlg.result() != int(QDialog::Accepted));
            dlg.reject();
            CHECK(QDir().rmdir(AiMemory::rulesPath()));
            CHECK_EQ(AiMemory::notes().list.size(), 2);
            CHECK(AiMemory::setRules("Regel neu"));
        }
        QFile::remove(AiMemory::notesPath());
    }
}

// Round 2 (fix2-brief): Regressions 1, 2, 4, 6 and UI items D, E
void testReviewDialogRound2()
{
    for (const AiMemory::Note& n : AiMemory::notes().list) CHECK(AiMemory::removeNote(n.id));
    CHECK(AiMemory::setNotesEnabled(true));
    CHECK(AiMemory::setRules("Regel vorher"));
    AiMemory::setAdaptEnabled(false);

    // Regression 1: concurrent kind conversion on disk while editing text or scope must keep disk version, reload,
    // and inform the user in one line instead of writing newly edited preference text into an ordinary note
    {
        AiMemory::setAdaptEnabled(true);
        const int p1 = AiMemory::addNote("alter Vorlieben-Text", nullptr, nullptr, nullptr, AiMemory::Kind::Avoid, "gaming");
        const int p2 = AiMemory::addNote("zweite Vorliebe", nullptr, nullptr, nullptr, AiMemory::Kind::Likes, "vlog");
        CHECK(p1 > 0 && p2 > 0);
        AiMemory::setAdaptEnabled(false);
        {
            AiMemoryDialog dlgA;
            dlgA.show();
            auto* l = dlgA.findChild<QListWidget*>("ai_notes");
            auto* msg = dlgA.findChild<QLabel*>("ai_memory_message");
            if (!CHECK(l && msg)) return;
            // B concurrently converts p1 from Avoid to ordinary Note and saves
            CHECK(AiMemory::updateNote(p1, std::nullopt, AiMemory::Kind::Note, QString()));
            // A edits p1's text and presses OK
            l->item(0)->setText("geheimer neuer Vorlieben-Text");
            dlgA.accept();
            CHECK(dlgA.result() != int(QDialog::Accepted));
            CHECK(msg->isVisible() && msg->text().contains("anderswo"));
            // Disk kept B's version (ordinary note with old text, never exposed A's new preference text)
            const AiMemory::Notes now = AiMemory::notes();
            if (CHECK_EQ(now.list.size(), 2)) {
                CHECK_EQ(now.list[0].id, p1);
                CHECK(now.list[0].isOrdinary());
                CHECK_EQ(now.list[0].text, QString("alter Vorlieben-Text"));
            }
            // Dialog reloaded the list to show disk's version
            CHECK_EQ(l->count(), 2);
            CHECK_EQ(l->item(0)->text(), QString("alter Vorlieben-Text"));
            // Now test scope edit against concurrent kind change on p2
            CHECK(AiMemory::updateNote(p2, std::nullopt, AiMemory::Kind::Note, QString()));
            l->clearSelection();
            l->setCurrentRow(1);
            l->item(1)->setSelected(true);
            dlgA.findChild<QLineEdit*>("ai_note_scope")->setText("portrait 9:16");
            dlgA.accept();
            CHECK(dlgA.result() != int(QDialog::Accepted));
            CHECK(msg->isVisible() && msg->text().contains("anderswo"));
            const AiMemory::Notes afterScope = AiMemory::notes();
            if (CHECK_EQ(afterScope.list.size(), 2)) {
                CHECK(afterScope.list[1].isOrdinary());
                CHECK(afterScope.list[1].scope.isEmpty());
            }
        }
        QFile::remove(AiMemory::notesPath());
    }

    // Regression 4: after every successful write, the dialog updates its baseline so a second OK after an error
    // compares against what is on disk (both rules and notes baselines)
    {
        CHECK(AiMemory::setRules("Regel X"));
        const int n1 = AiMemory::addNote("Text X");
        AiMemory::setAdaptEnabled(true);
        const int p2 = AiMemory::addNote("Vorliebe alt", nullptr, nullptr, nullptr, AiMemory::Kind::Avoid, "gaming");
        AiMemory::setAdaptEnabled(false);
        CHECK(n1 > 0 && p2 > 0);
        // 4a: rules succeed (X -> Y), then notes fail (broken file); user reverts rules back to X, fixes notes, retries OK
        {
            AiMemoryDialog dlg;
            dlg.show();
            auto* rulesEdit = dlg.findChild<QPlainTextEdit*>("ai_rules");
            auto* l = dlg.findChild<QListWidget*>("ai_notes");
            rulesEdit->setPlainText("Regel Y");
            l->item(0)->setText("Text Y");
            QFile orig(AiMemory::notesPath());
            CHECK(orig.open(QIODevice::ReadOnly));
            const QByteArray backup = orig.readAll();
            orig.close();
            write(AiMemory::notesPath(), "{ kaputt");
            dlg.accept();
            CHECK(dlg.result() != int(QDialog::Accepted));
            CHECK_EQ(AiMemory::rules(), QString("Regel Y"));
            // Restore notes file and revert rules back to "Regel X" in the same open dialog
            write(AiMemory::notesPath(), backup);
            rulesEdit->setPlainText("Regel X");
            dlg.accept();
            CHECK_EQ(dlg.result(), int(QDialog::Accepted));
            CHECK_EQ(AiMemory::rules(), QString("Regel X"));
            CHECK_EQ(AiMemory::notes().list[0].text, QString("Text Y"));
        }
        // 4b: note 1 edited X -> Y while note 2 hits concurrent kind change (skipped, dialog stays open after partial save);
        // user reverts note 1 back to X and clicks OK -> disk must get X (not stale Y)
        {
            CHECK(AiMemory::updateNote(n1, QString("Text X"), std::nullopt, std::nullopt));
            AiMemoryDialog dlg;
            dlg.show();
            auto* l = dlg.findChild<QListWidget*>("ai_notes");
            CHECK(AiMemory::updateNote(p2, std::nullopt, AiMemory::Kind::Note, QString()));
            l->item(0)->setText("Text Y");
            l->item(1)->setText("Vorliebe neu");
            dlg.accept();
            CHECK(dlg.result() != int(QDialog::Accepted));
            CHECK_EQ(AiMemory::notes().list[0].text, QString("Text Y"));
            // Dialog reloaded list; now revert note 1 back to "Text X" and accept
            l->item(0)->setText("Text X");
            dlg.accept();
            CHECK_EQ(dlg.result(), int(QDialog::Accepted));
            CHECK_EQ(AiMemory::notes().list[0].text, QString("Text X"));
        }
        QFile::remove(AiMemory::notesPath());
    }

    // Regression 6: switching a preference to Note and back to Likes remembers its scope; saving as Note clears it
    {
        AiMemory::setAdaptEnabled(true);
        const int p = AiMemory::addNote("ruhige Kamera", nullptr, nullptr, nullptr, AiMemory::Kind::Likes, "gaming");
        CHECK(p > 0);
        // Switch Likes -> Note -> Likes without saving in between, then OK -> scope "gaming" preserved
        {
            AiMemoryDialog dlg;
            dlg.show();
            auto* l = dlg.findChild<QListWidget*>("ai_notes");
            auto* kindBox = dlg.findChild<QComboBox*>("ai_note_kind");
            auto* scopeEdit = dlg.findChild<QLineEdit*>("ai_note_scope");
            l->setCurrentRow(0);
            l->item(0)->setSelected(true);
            CHECK_EQ(scopeEdit->text(), QString("gaming"));
            kindBox->setCurrentIndex(kindBox->findData(int(AiMemory::Kind::Note)));
            CHECK(!scopeEdit->isEnabled() && scopeEdit->text().isEmpty());
            kindBox->setCurrentIndex(kindBox->findData(int(AiMemory::Kind::Likes)));
            CHECK(scopeEdit->isEnabled());
            CHECK_EQ(scopeEdit->text(), QString("gaming"));
            dlg.accept();
            CHECK_EQ(dlg.result(), int(QDialog::Accepted));
            const AiMemory::Notes now = AiMemory::notes();
            if (CHECK_EQ(now.list.size(), 1)) {
                CHECK(now.list[0].kind == AiMemory::Kind::Likes);
                CHECK_EQ(now.list[0].scope, QString("gaming"));
            }
        }
        // Switch Likes -> Note and save -> scope cleared on disk
        {
            AiMemoryDialog dlg;
            dlg.show();
            auto* l = dlg.findChild<QListWidget*>("ai_notes");
            auto* kindBox = dlg.findChild<QComboBox*>("ai_note_kind");
            l->setCurrentRow(0);
            l->item(0)->setSelected(true);
            kindBox->setCurrentIndex(kindBox->findData(int(AiMemory::Kind::Note)));
            dlg.accept();
            CHECK_EQ(dlg.result(), int(QDialog::Accepted));
            const AiMemory::Notes now = AiMemory::notes();
            if (CHECK_EQ(now.list.size(), 1)) {
                CHECK(now.list[0].isOrdinary());
                CHECK(now.list[0].scope.isEmpty());
            }
        }
        QFile::remove(AiMemory::notesPath());
    }

    // Item D (notes list height & stretch) + Item E (resting preferences notice) + 360 px width check
    {
        AiMemory::setAdaptEnabled(false);
        const int o1 = AiMemory::addNote("Normale Notiz eins");
        const int o2 = AiMemory::addNote("Normale Notiz zwei");
        CHECK(o1 > 0 && o2 > 0);
        // Adapt OFF, only ordinary notes -> resting notice hidden
        {
            AiMemoryDialog dlg;
            dlg.show();
            QApplication::processEvents();
            auto* resting = dlg.findChild<QLabel*>("ai_preferences_resting");
            if (CHECK(resting)) CHECK(!resting->isVisible());
        }
        // Add a preference; with adapt OFF -> resting notice visible; list height >= 180 and gets the stretch
        AiMemory::setAdaptEnabled(true);
        const int p1 = AiMemory::addNote("Lieber ruhige Schnitte", nullptr, nullptr, nullptr, AiMemory::Kind::Likes, "gaming");
        CHECK(p1 > 0);
        AiMemory::setAdaptEnabled(false);
        {
            AiMemoryDialog dlg;
            dlg.show();
            QApplication::processEvents();
            auto* resting = dlg.findChild<QLabel*>("ai_preferences_resting");
            auto* list = dlg.findChild<QListWidget*>("ai_notes");
            auto* tabs = dlg.findChild<QTabWidget*>("ai_rules_tabs");
            if (!CHECK(resting && list && tabs)) return;
            CHECK(resting->isVisible());
            CHECK_EQ(resting->text(), T("Vorlieben ruhen: „KI an mich anpassen“ ist aus."));
            // Item D: list at least 180 px at default size, and grows more than the rules tabs when window grows
            if (dlg.layout()) dlg.layout()->activate();
            const int dlgH0 = dlg.height();
            const int listH0 = list->height();
            const int tabsH0 = tabs->height();
            CHECK(listH0 >= 180);
            dlg.resize(dlg.width(), dlgH0 + 200);
            QApplication::processEvents();
            if (dlg.layout()) dlg.layout()->activate();
            CHECK((list->height() - listH0) > (tabs->height() - tabsH0));
            // Still usable at 360 px width with resting notice shown
            CHECK(dlg.minimumSizeHint().width() <= 360);
            dlg.resize(360, dlg.height());
            QApplication::processEvents();
            CHECK(dlg.width() <= 360);
            // Converting the last preference to an ordinary note hides the resting notice immediately
            list->clearSelection();
            list->setCurrentRow(2);
            list->item(2)->setSelected(true);
            dlg.findChild<QComboBox*>("ai_note_kind")->setCurrentIndex(
                dlg.findChild<QComboBox*>("ai_note_kind")->findData(int(AiMemory::Kind::Note)));
            CHECK(!resting->isVisible());
        }
        // Adapt ON with preferences -> resting notice hidden
        AiMemory::setAdaptEnabled(true);
        {
            AiMemoryDialog dlg;
            dlg.show();
            QApplication::processEvents();
            auto* resting = dlg.findChild<QLabel*>("ai_preferences_resting");
            if (CHECK(resting)) CHECK(!resting->isVisible());
        }
        // English translations exist for the new dialog strings
        for (const char* key : {"Vorlieben ruhen: „KI an mich anpassen“ ist aus.",
                                "Eine Notiz wurde anderswo geändert – die Liste wurde neu geladen.",
                                "Mindestens eine Notiz wurde anderswo geändert – die Liste wurde neu geladen."}) {
            const QString de = QString::fromUtf8(key);
            const QString en = I18n::translate("en", key);
            CHECK(!en.isEmpty() && en != de);
        }
        AiMemory::setAdaptEnabled(false);
        AiMemory::setAdaptOffered(false);
        QFile::remove(AiMemory::notesPath());
    }
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QTemporaryDir data;
    qputenv("XDG_DATA_HOME", data.path().toUtf8());
    QApplication app(argc, argv);
    Theme::apply(app);
    if (!CHECK(AiMemory::rulesPath().startsWith(data.path()))) return Check::result(); // never the user's own files
    core();
    preferencesSelection();
    prompt();
    commands();
    testReviewCoreAndCli();
    projectRules();
    suggestion();
    dialog();
    testReviewDialog();
    testReviewDialogRound2();
    return Check::result();
}
