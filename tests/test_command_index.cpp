// SPDX-License-Identifier: AGPL-3.0-only
// Command index (core/CommandIndex.h): fuzzy, typo tolerant, bilingual search over names, menus/pages, ids and
// choices; nearest hits for a wrong id; toggle and choice values as the AI gives them.

#include "check.h"

#include "core/CommandIndex.h"
#include "core/I18n.h"

#include <QCoreApplication>

using namespace CommandIndex;

namespace {

Entry make(const QString& id, Kind kind, const QString& name, const QStringList& alt, const QString& where)
{
    Entry e;
    e.id = id;
    e.kind = kind;
    e.name = name;
    e.alt = alt;
    e.where = where;
    return e;
}

QVector<Entry> sample()
{
    QVector<Entry> v;
    v << make("scrub_audio", Kind::Toggle, "Ton beim Scrubben", {"Audio scrubbing"}, "Wiedergabe");
    v.last().value = "on";
    v << make("timeline_scrub_audio", Kind::Choice, "Ton beim Scrubben", {"Audio scrubbing"},
              "Einstellungen › Timeline › Wiedergabe");
    v.last().choices = {{"on", "An", {"On"}}, {"off", "Aus", {"Off"}}};
    v.last().value = "on";
    v << make("split", Kind::Action, "Clip teilen", {"Split clip"}, "Timeline");
    v << make("project_save", Kind::Action, "Projekt speichern", {"Save project"}, "Datei");
    v << make("loop_inout", Kind::Toggle, "Im Bereich wiederholen", {"Loop in range"}, "Wiedergabe");
    v << make("settings_ui_scale", Kind::Choice, "Größe", {"Size"}, "Einstellungen › Allgemein");
    v << make("show_clip_names", Kind::Toggle, "Clipnamen anzeigen", {"Show clip names"}, "Timeline › Timeline-Ansicht");
    return v;
}

QString first(const QVector<Entry>& v, const QString& q)
{
    const QVector<Hit> h = search(v, q, 5);
    return h.isEmpty() ? QString() : v[h.first().index].id;
}

void testSearch()
{
    const QVector<Entry> v = sample();
    CHECK(search(v, "", 5).isEmpty());
    CHECK_EQ(first(v, "Ton beim Scrubben"), QString("scrub_audio")); // the shorter where wins nothing: same name -> first
    CHECK(QStringList{"scrub_audio", "timeline_scrub_audio"}.contains(first(v, "scrub ton")));
    CHECK(QStringList{"scrub_audio", "timeline_scrub_audio"}.contains(first(v, "audio scrubbing")));
    // Typos
    CHECK(QStringList{"scrub_audio", "timeline_scrub_audio"}.contains(first(v, "skrubben")));
    CHECK_EQ(first(v, "speicher projkt"), QString("project_save"));
    CHECK_EQ(first(v, "clip namen"), QString("show_clip_names"));
    CHECK_EQ(first(v, "save"), QString("project_save"));
    CHECK_EQ(first(v, "split"), QString("split"));
    // Umlauts either way
    CHECK_EQ(first(v, "groesse"), QString("settings_ui_scale"));
    CHECK_EQ(first(v, "grosse"), QString("settings_ui_scale"));
    // Every word must match
    CHECK(search(v, "scrubben xylophon", 5).isEmpty());
    // Both scrub entries, the settings one also by its page
    CHECK_EQ(first(v, "einstellungen scrubben"), QString("timeline_scrub_audio"));
    CHECK(search(v, "a", 3).size() <= 3);
}

void testNearest()
{
    const QVector<Entry> v = sample();
    CHECK_EQ(find(v, "loop_inout"), 4);
    CHECK_EQ(find(v, "nope"), -1);
    const QVector<Hit> h = nearest(v, "timeline_scrub_sound", 3);
    CHECK(!h.isEmpty() && v[h.first().index].id.contains("scrub"));
    CHECK(!nearest(v, "scrubaudio", 3).isEmpty() || !nearest(v, "scrub_audo", 3).isEmpty());
}

void testValues()
{
    CHECK_EQ(toggleValue("off", "on"), QString("off"));
    CHECK_EQ(toggleValue("AN", "off"), QString("on"));
    CHECK_EQ(toggleValue("true", "off"), QString("on"));
    CHECK_EQ(toggleValue("toggle", "on"), QString("off"));
    CHECK_EQ(toggleValue("maybe", "on"), QString());
    const Entry e = sample()[1];
    CHECK_EQ(choiceIndex(e, "off"), 1);
    CHECK_EQ(choiceIndex(e, "Aus"), 1);
    CHECK_EQ(choiceIndex(e, "ON"), 0);
    CHECK_EQ(choiceIndex(e, "2"), 1);
    CHECK_EQ(choiceIndex(e, "loud"), -1);
    CHECK_EQ(slug("Whole timeline"), QString("whole_timeline"));
    CHECK_EQ(fold("Größe"), QString("grosse"));
}

void testI18nNames()
{
    I18n::install("de");
    // A German source text: its English beside it
    const QStringList de = I18n::otherNames("Projekt speichern");
    CHECK(!de.isEmpty());
    I18n::switchTo("en");
    const QString shown = T("Projekt speichern");
    CHECK_EQ(I18n::sourceOf(shown), QString("Projekt speichern"));
    CHECK(I18n::otherNames(shown).contains("Projekt speichern"));
    CHECK_EQ(I18n::englishOf(shown), shown);
    CHECK(I18n::otherNames("no such text 123").isEmpty());
    I18n::switchTo("de");
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QCoreApplication app(argc, argv);
    Check::initApp("command_index");
    testSearch();
    testNearest();
    testValues();
    testI18nNames();
    return Check::result();
}
