// SPDX-License-Identifier: AGPL-3.0-only
// Command search and the AI's settings (app/MainWindowCommands.cpp, app/CommandPalette, app/SettingsIndex): the
// index holds menu commands, settings fields, pages and tours; Ctrl+K opens the palette, typing finds, Enter runs;
// `app set` changes only what is on the allow-list, answers wrong values, and each change can be undone; a test run
// never changes settings. Shift+S "Ton beim Scrubben" is found as a ticked switch in Wiedergabe and in
// Einstellungen › Timeline.

#include "check.h"

#include "app/AiChat.h"
#include "app/CommandPalette.h"
#include "app/InputBindings.h"
#include "app/MainWindow.h"
#include "app/Theme.h"
#include "core/CommandIndex.h"
#include "core/I18n.h"
#include "engine/Engine.h"
#include "ui/timeline/TimelineOptions.h"

#include <QAction>
#include <QApplication>
#include <QJsonObject>
#include <QLineEdit>
#include <QSettings>
#include <QTest>
#include <clocale>

using CommandIndex::Entry;
using CommandIndex::Kind;

namespace {

const Entry* entry(const QVector<Entry>& v, const QString& id)
{
    const int i = CommandIndex::find(v, id);
    return i < 0 ? nullptr : &v[i];
}

void testIndex(MainWindow& w)
{
    const QVector<Entry> v = w.commandIndex(true);
    const Entry* scrub = entry(v, "scrub_audio");
    if (!CHECK(scrub)) return;
    CHECK(scrub->kind == Kind::Toggle);
    CHECK(scrub->where.startsWith(T("Wiedergabe")));
    CHECK_EQ(scrub->shortcut, QKeySequence("Shift+S").toString(QKeySequence::NativeText));
    CHECK(scrub->settable);
    const Entry* setting = entry(v, "timeline_scrub_audio");
    if (CHECK(setting)) {
        CHECK(setting->kind == Kind::Choice);
        CHECK(setting->where.contains(T("Timeline")));
        CHECK_EQ(setting->name, T("Ton beim Scrubben"));
        CHECK(setting->settable);
        CHECK_EQ(setting->choices.size(), 2);
    }
    CHECK(entry(v, "settings_page_timeline"));
    CHECK(entry(v, "command_palette"));
    // Not on the allow-list
    for (const char* id : {"quit", "project_save", "settings_language", "settings_ui_scale", "update_hint"})
        if (const Entry* e = entry(v, id)) CHECK(!e->settable);
    bool tour = false;
    for (const Entry& e : v) tour |= e.kind == Kind::Tour;
    CHECK(tour);
    // The search finds both scrub entries for German and English words, with typos
    for (const char* q : {"scrub ton", "ton beim scrubben", "skrubben", "scrubbing"}) {
        QStringList ids;
        for (const CommandIndex::Hit& h : CommandIndex::search(v, q, 5)) ids << v[h.index].id;
        CHECK(ids.contains("scrub_audio"));
    }
}

void testPalette(MainWindow& w)
{
    QAction* a = InputBindings::instance().action("command_palette");
    if (!CHECK(a)) return;
    CHECK_EQ(a->shortcut(), QKeySequence("Ctrl+K"));
    a->trigger();
    CommandPalette* p = w.commandPalette();
    if (!CHECK(p && p->isVisible())) return;
    QApplication::processEvents();
    QTest::keyClicks(p->field(), "scrubben");
    QApplication::processEvents();
    CHECK(p->shownIds().contains("scrub_audio"));
    CHECK(p->shownIds().contains("timeline_scrub_audio"));
    // Enter on the switch flips it (after the palette closed)
    QAction* scrub = InputBindings::instance().action("scrub_audio");
    while (p->currentId() != "scrub_audio" && !p->shownIds().isEmpty()) QTest::keyClick(p->field(), Qt::Key_Down);
    const bool was = scrub->isChecked();
    QTest::keyClick(p->field(), Qt::Key_Return);
    CHECK(!p->isVisible());
    QApplication::processEvents();
    CHECK(scrub->isChecked() != was);
    scrub->trigger(); // back
    // Esc closes; the last choice comes first with an empty query
    a->trigger();
    CHECK(p->isVisible());
    CHECK(p->shownIds().value(0) == "scrub_audio");
    QTest::keyClick(p->field(), Qt::Key_Escape);
    CHECK(!p->isVisible());
}

void testSet(MainWindow& w)
{
    QJsonObject r;
    QString code, error;
    // Not allowed / unknown / wrong value
    CHECK(!w.liveSetCommand("quit", {}, &r, &code, &error));
    CHECK_EQ(code, QString("NOT_ALLOWED"));
    CHECK(!w.liveSetCommand("settings_language", "en", &r, &code, &error));
    CHECK_EQ(code, QString("NOT_ALLOWED"));
    CHECK(!w.liveSetCommand("no_such_thing", "on", &r, &code, &error));
    CHECK_EQ(code, QString("NOT_FOUND"));
    CHECK(!w.liveSetCommand("scrub_audio", "loud", &r, &code, &error));
    CHECK_EQ(code, QString("BAD_VALUE"));

    // A switch (action): off, undo -> on again
    QAction* scrub = InputBindings::instance().action("scrub_audio");
    scrub->setChecked(true);
    CHECK(w.liveSetCommand("scrub_audio", "off", &r, &code, &error));
    CHECK(!scrub->isChecked());
    CHECK_EQ(r["value"].toString(), QString("off"));
    CHECK_EQ(r["before"].toString(), QString("on"));
    const int token = r["undo"].toInt();
    CHECK(token > 0);
    CHECK(w.undoCommandChange(token));
    CHECK(scrub->isChecked());
    CHECK(!w.undoCommandChange(token)); // once

    // A setting (dialog field): Settings › Timeline › Ton beim Scrubben (this window is no test run: isolated settings)
    TimelineOptions::setScrubAudio(true);
    CHECK(w.liveSetCommand("timeline_scrub_audio", "off", &r, &code, &error));
    CHECK(!TimelineOptions::scrubAudio());
    const int t2 = r["undo"].toInt();
    CHECK(w.undoCommandChange(t2));
    CHECK(TimelineOptions::scrubAudio());
    // The same value again: nothing changes, no undo
    CHECK(w.liveSetCommand("timeline_scrub_audio", "on", &r, &code, &error));
    CHECK(!r["changed"].toBool());
    CHECK(!r.contains("undo"));
}

void testChatLine(MainWindow& w)
{
    // The own chat's command: a line with its undo
    AiChat* chat = w.findChild<AiChat*>();
    if (!CHECK(chat)) return;
    const int before = int(chat->entries().size());
    w.liveCommandRunning(true, true);
    QJsonObject r;
    QString code, error;
    CHECK(w.liveSetCommand("show_clip_names", "toggle", &r, &code, &error));
    w.liveCommandRunning(false, true);
    if (!CHECK_EQ(int(chat->entries().size()), before + 1)) return;
    const AiChat::Entry& e = chat->entries().last();
    CHECK(e.kind == AiChat::Entry::Kind::Change);
    CHECK(e.text.startsWith(T("KI: %1").arg(T("Clipnamen anzeigen"))));
    CHECK(e.state == AiChat::Entry::State::Running);
    CHECK(w.undoCommandChange(e.change));
    CHECK(chat->entries().last().state == AiChat::Entry::State::Stopped);
}

// Review fixes: a settings field whose own name starts with settings_ beside an action of the rest of it
// (settings_magnetic_main / magnetic_main); pages already shown change nothing; numbers within their range; the
// on/off and none ids stay the same in an English UI ("Aus" and "Keine" are both "None" there)
void testReviewFixes(MainWindow& w)
{
    QJsonObject r;
    QString code, error;
    const QVector<Entry> v = w.commandIndex(true);
    const Entry* magnetic = entry(v, "settings_magnetic_main");
    if (CHECK(magnetic)) CHECK_EQ(magnetic->field, QString("settings_magnetic_main"));
    const bool was = QSettings().value("timeline/magneticMain", true).toBool();
    CHECK(w.liveSetCommand("settings_magnetic_main", was ? "off" : "on", &r, &code, &error));
    CHECK_EQ(QSettings().value("timeline/magneticMain", true).toBool(), !was);
    CHECK(w.undoCommandChange(r["undo"].toInt()));
    CHECK_EQ(QSettings().value("timeline/magneticMain", true).toBool(), was);

    // Pages: the same page = no change, no undo; another one and back by undo
    CHECK(w.liveShowPage("edit"));
    CHECK(w.liveSetCommand("page_edit", {}, &r, &code, &error));
    CHECK(!r["changed"].toBool());
    CHECK(!r.contains("undo"));
    CHECK(w.liveSetCommand("page_media", {}, &r, &code, &error));
    CHECK_EQ(w.livePage(), QString("media"));
    CHECK(w.undoCommandChange(r["undo"].toInt()));
    CHECK_EQ(w.livePage(), QString("edit"));

    // Numbers: in range, out of range names the range
    const Entry* still = entry(v, "timeline_still_seconds");
    if (CHECK(still)) CHECK(still->settable && still->kind == Kind::Number);
    const double before = TimelineOptions::stillSeconds();
    CHECK(w.liveSetCommand("timeline_still_seconds", "7,5", &r, &code, &error));
    CHECK_EQ(TimelineOptions::stillSeconds(), 7.5);
    CHECK(!w.liveSetCommand("timeline_still_seconds", "9999", &r, &code, &error));
    CHECK_EQ(code, QString("BAD_VALUE"));
    CHECK(error.contains("600"));
    TimelineOptions::setStillSeconds(before);

    // English UI: the same ids
    I18n::switchTo("en");
    const QVector<Entry> en = w.commandIndex(true);
    const auto values = [&en](const char* id) {
        QStringList out;
        if (const Entry* e = entry(en, id))
            for (const CommandIndex::Choice& c : e->choices) out << c.value;
        return out;
    };
    CHECK_EQ(values("timeline_scrub_audio"), (QStringList{"on", "off"}));
    CHECK(values("timeline_thumbnails").contains("none"));
    CHECK(!values("timeline_thumbnails").contains("off"));
    I18n::switchTo("de");
    CHECK_EQ(values("timeline_scrub_audio"), (QStringList{"on", "off"}));
}

// Ctrl+K also from a text field (a line edit keeps it for "delete to the end of the line" otherwise)
void testKeyInField(MainWindow& w)
{
    auto* field = new QLineEdit(w.centralWidget());
    field->show();
    field->setFocus();
    QApplication::processEvents();
    if (!CHECK(field->hasFocus())) return;
    QTest::keyClick(field, Qt::Key_K, Qt::ControlModifier);
    QApplication::processEvents();
    CHECK(w.commandPalette() && w.commandPalette()->isVisible());
    // The key again (now in the palette's field): closed
    QTest::keyClick(w.commandPalette()->field(), Qt::Key_K, Qt::ControlModifier);
    QApplication::processEvents();
    CHECK(!w.commandPalette()->isVisible());
    delete field;
}

void testTestRun(MainWindow& w)
{
    // A test run: settings are never changed (actions still flip in memory)
    w.disableAutosave();
    TimelineOptions::setScrubAudio(true);
    QJsonObject r;
    QString code, error;
    CHECK(!w.liveSetCommand("timeline_scrub_audio", "off", &r, &code, &error));
    CHECK_EQ(code, QString("TEST_RUN"));
    CHECK(TimelineOptions::scrubAudio());
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("command_palette");
    I18n::install("de");
    Theme::apply(app);
    InputBindings::instance().load();
    Check::initEngine();
    Engine engine;
    QString err;
    if (!CHECK(engine.init(&err))) return Check::result();
    std::setlocale(LC_NUMERIC, "C");
    {
        MainWindow w(&engine);
        w.resize(1400, 900);
        w.show();
        w.activateWindow();
        QApplication::processEvents();
        testIndex(w);
        testPalette(w);
        testSet(w);
        testChatLine(w);
        testReviewFixes(w);
        testKeyInField(w);
        testTestRun(w);
    }
    return Check::result();
}
