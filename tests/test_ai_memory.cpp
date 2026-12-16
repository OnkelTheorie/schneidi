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
#include "core/Project.h"
#include "core/ProjectFile.h"

#include <QApplication>
#include <QCheckBox>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTemporaryDir>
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
}

void commands()
{
    CHECK(!run("guide", {}).contains("user_rules") && !run("guide", {}).contains("user_notes"));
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
        CHECK(!g.contains("user_rules") && !g.contains("user_notes"));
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
    prompt();
    commands();
    projectRules();
    suggestion();
    dialog();
    return Check::result();
}
