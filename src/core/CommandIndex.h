// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// One index of what the user can do and set in the app: the menu commands (QActions of InputBindings), the app
// settings (Settings dialog fields), the settings pages and the tours. The command search (Help › Search
// Command…, Ctrl+K: app/CommandPalette) and the AI (`app action=settings find=…` / `app action=set`: cli/Live)
// both search it here, so both find the same things the same way. The app fills it (MainWindow::commandIndex);
// this part has no widgets and is tested on its own (tests/test_command_index.cpp).
//
// Search: fuzzy and typo tolerant, over the UI language, the German source text and English at once ("scrub ton",
// "skrubben", "sound scrubbing" all find "Ton beim Scrubben"). Every word of the query has to match something of the
// entry (its name, menu or settings page, id, choices); the best ones come first.

#include <QString>
#include <QStringList>
#include <QVector>

namespace CommandIndex {

enum class Kind {
    Action, // a menu command: runs
    Toggle, // on/off: a checkable command or a check box in the settings
    Choice, // one of several values (a settings box)
    Number, // a number field in the settings
    Text,   // a text field in the settings (only opens its page)
    Page,   // a settings page
    Tour,   // an in-app tour
};
QString kindId(Kind kind); // "action", "toggle", "choice", "number", "text", "page", "tour"

struct Choice {
    QString value;   // stable id for the AI ("on", "whole_timeline", "60")
    QString name;    // shown (UI language)
    QStringList alt; // other names: the German source, English
};

struct Entry {
    QString id;      // action id (keybindings.json), settings field id, "settings_page_<tab>", "tour_<id>"
    Kind kind = Kind::Action;
    QString name;    // in the UI language
    QStringList alt; // the same name in German (source) and English, for the search
    QString where;   // menu path or settings page ("Wiedergabe", "Einstellungen › Timeline")
    QStringList whereAlt;
    QStringList keywords; // more words to find it by (a settings group's title, a hint)
    QString shortcut;     // its key, native text (empty = none)
    QString value;        // Toggle "on"/"off", Choice: a Choice::value, Number: the number; empty if none
    QVector<Choice> choices;
    double min = 0, max = 0; // Number
    bool enabled = true;     // a command that cannot run now
    bool settable = false;   // the AI may change or run it (the allow-list: app/MainWindowCommands.cpp)
    QString field;           // settings fields: the dialog field's object name (the id may differ)
    QString page;            // settings fields: the page it is on (tab id: "general", "timeline", "ai", …)
};

struct Hit {
    int index = -1; // into the searched entries
    double score = 0;
};

// Lower case, accents and umlauts folded ("Größe" -> "grosse", "ä" and "ae" both -> "a"): what the search compares
QString fold(const QString& text);
// The best `limit` entries for `query`, best first (empty query: none)
QVector<Hit> search(const QVector<Entry>& entries, const QString& query, int limit);
// An id the index does not know: the entries that look most like it (its words, typos), for "did you mean"
QVector<Hit> nearest(const QVector<Entry>& entries, const QString& id, int limit);
int find(const QVector<Entry>& entries, const QString& id); // index of the entry with that id, -1

// The value as shown (UI language): "An"/"Aus", the choice's name, the number
QString valueText(const Entry& e);
// A value given by the AI for a Toggle: "on"/"off" (also true/false, 1/0, an/aus, ein, yes/no; "toggle" = the other
// one). Empty = not a toggle value
QString toggleValue(const QString& given, const QString& current);
// The choice a value means: its id, its name in any of its languages (folded) or its number in the list (1-based).
// -1 = none
int choiceIndex(const Entry& e, const QString& given);
// A stable value id from a (English) text: "Whole timeline" -> "whole_timeline"
QString slug(const QString& text);

} // namespace CommandIndex
