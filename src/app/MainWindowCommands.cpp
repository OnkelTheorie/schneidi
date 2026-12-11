// SPDX-License-Identifier: AGPL-3.0-only
// MainWindow: the command index (core/CommandIndex.h) - the command search (Help › Search Command…, Ctrl+K) and the
// AI's `app action=settings` / `app action=set` (cli/CommandsProject.cpp::cmdApp) read the same entries here.
#include "app/MainWindow.h"

#include "app/AiChat.h"
#include "app/CommandPalette.h"
#include "app/InputBindings.h"
#include "app/SettingsDialog.h"
#include "app/SettingsIndex.h"
#include "app/TourManager.h"
#include "core/I18n.h"
#include "core/Tours.h"

#include <QAction>
#include <QApplication>
#include <QKeyEvent>
#include <QJsonObject>
#include <QMenu>
#include <QSet>
#include <QStatusBar>
#include <QTimer>

using CommandIndex::Entry;
using CommandIndex::Kind;

namespace {

// The AI's allow-list (app action=set): switches and views it may flip, pages it may show - nothing that deletes,
// quits, opens files or dialogs of its own, touches the AI's connection or rights, or downloads. Clip commands are
// edits (the `edit` ops do them, as one undo step of the project)
const QSet<QString>& aiActions()
{
    static const QSet<QString> ids{
        // switches (checkable): flipped back by their undo
        "scrub_audio", "loop_inout", "use_proxy", "color_bypass", "gpu_decode", "magnetic_main", "linked_selection",
        "leave_out_sound", "split_on_tracks", "show_clip_names", "show_clip_durations", "show_graded_thumbnails",
        "show_timeline_overview", "viewer_large", "viewer_full_screen", "app_full_screen", "viewer_second_screen",
        "scopes_window",
        // commands that flip something (undo: the same again)
        "snapping", "toggle_effects", "toggle_media_storage", "toggle_mixer", "toggle_transcript", "toggle_scopes",
        // the app's pages (undo: the page before)
        "page_media", "page_direct", "page_edit", "page_comp", "page_color", "page_studio", "page_deliver"};
    return ids;
}
bool flipsAgain(const QString& id) { return id == "snapping" || id.startsWith("toggle_"); }

// Settings the AI may not change although they are switches or choices: they restart or rebuild the window under the
// running chat (language, size, touch mode, layout form), ask a question of their own (proxy quality), or let the app
// go online by itself (update check)
const QSet<QString>& aiDeniedSettings()
{
    static const QSet<QString> ids{"settings_language", "settings_ui_scale", "settings_touch_mode",
                                   "settings_phone_layout", "proxy_quality", "update_hint"};
    return ids;
}

QString plain(QString text) { return text.remove('&'); }

// "Wiedergabe › Render-Cache": the menus an action sits in (the first one), else its key bindings category
QString menuPath(QAction* a, const QString& category)
{
    for (QObject* o : a->associatedObjects())
        if (auto* menu = qobject_cast<QMenu*>(o)) {
            QStringList path;
            for (QMenu* m = menu; m; m = qobject_cast<QMenu*>(m->parent()))
                if (!m->title().isEmpty()) path.prepend(plain(m->title()));
            if (!path.isEmpty()) return path.join(" › ");
        }
    return category;
}

QStringList altPath(const QString& path)
{
    QStringList out;
    for (const QString& part : path.split(" › ")) out += SettingsIndex::alt(part);
    return out;
}

QString changeText(const Entry& e, const QString& value)
{
    if (e.kind == Kind::Toggle) return T("KI: %1 %2").arg(e.name, value == "on" ? T("an") : T("aus"));
    if (e.kind == Kind::Choice) {
        for (const CommandIndex::Choice& c : e.choices)
            if (c.value == value) return T("KI: %1: %2").arg(e.name, c.name);
    }
    return T("KI: %1").arg(e.name);
}

// The command search's key also from a text field of the window: a line edit takes Ctrl+K itself (delete to the
// end of the line) before any window shortcut. Its ShortcutOverride is kept from the field, so the shortcut fires
class PaletteKeys : public QObject {
public:
    explicit PaletteKeys(QWidget* window) : QObject(window), m_window(window) { setObjectName("palette_keys"); }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        if (event->type() != QEvent::ShortcutOverride) return false;
        auto* w = qobject_cast<QWidget*>(watched);
        if (!w || w->window() != m_window) return false;
        QAction* a = InputBindings::instance().action("command_palette");
        if (!a || !InputBindings::matches(a, static_cast<QKeyEvent*>(event))) return false;
        event->ignore();
        return true;
    }

private:
    QWidget* m_window;
};

} // namespace

void MainWindow::installPaletteKeys()
{
    if (findChild<QObject*>("palette_keys", Qt::FindDirectChildrenOnly)) return; // once (buildActions runs per rebuild)
    qApp->installEventFilter(new PaletteKeys(this));
}

QVector<Entry> MainWindow::commandIndex(bool withSettings)
{
    QVector<Entry> out;
    QSet<QString> ids;
    for (const InputBindings::Entry& b : InputBindings::instance().entries()) {
        QAction* a = b.action;
        // (keys of one panel only act there: not from the search)
        if (!a || !b.scope.isEmpty() || a->menu() || plain(a->text()).trimmed().isEmpty()) continue;
        Entry e;
        e.id = b.id;
        e.kind = a->isCheckable() ? Kind::Toggle : Kind::Action;
        e.name = plain(a->text());
        e.alt = SettingsIndex::alt(e.name);
        e.where = menuPath(a, b.category);
        e.whereAlt = altPath(e.where);
        e.shortcut = a->shortcut().toString(QKeySequence::NativeText);
        if (a->isCheckable()) e.value = a->isChecked() ? "on" : "off";
        e.enabled = a->isEnabled();
        e.settable = aiActions().contains(b.id);
        ids.insert(e.id);
        out << e;
    }
    // Tours (Help › Tours)
    const QString toursWhere = T("Hilfe") + " › " + T("Rundgänge");
    for (const Tour& t : Tours::builtIn()) {
        Entry e;
        e.id = "tour_" + t.id;
        e.kind = Kind::Tour;
        e.name = T(t.title);
        e.alt = SettingsIndex::alt(e.name);
        e.where = toursWhere;
        e.whereAlt = altPath(toursWhere);
        e.keywords << T("Rundgang") << "tour";
        e.enabled = m_tours != nullptr;
        out << e;
    }
    if (!withSettings) return out;
    // Settings: what the dialog shows now (never shown itself)
    SettingsDialog dlg(m_aiSettings, this, true);
    prepareSettingsDialog(dlg);
    for (SettingsIndex::Field& f : SettingsIndex::fields(dlg)) {
        Entry& e = f.entry;
        if (ids.contains(e.id)) e.id = "settings_" + e.id; // (an action of the same id)
        e.settable = e.kind == Kind::Page
                     || ((e.kind == Kind::Toggle || e.kind == Kind::Choice || e.kind == Kind::Number) && (e.page == "general" || e.page == "timeline")
                         && !aiDeniedSettings().contains(e.id) && e.enabled);
        out << e;
    }
    return out;
}

void MainWindow::commandSearch()
{
    if (m_palette && m_palette->isVisible()) { // the key again: closed
        m_palette->dismiss();
        return;
    }
    if (!m_palette || m_paletteGeneration != I18n::generation()) {
        delete m_palette;
        m_palette = new CommandPalette(this);
        m_paletteGeneration = I18n::generation();
        connect(m_palette, &CommandPalette::chosen, this, [this](const QString& id) {
            // After the palette is gone: the command acts on the window as from its menu
            QTimer::singleShot(0, this, [this, id] {
                if (!runCommand(id)) statusBar()->showMessage(T("Gerade nicht verfügbar."), 4000);
            });
        });
    }
    // The commands at once, the settings (read from a settings dialog, a few ms) right after the palette shows
    m_palette->setRecent(m_paletteRecent);
    m_palette->setEntries(commandIndex(false));
    m_palette->popup();
    QTimer::singleShot(0, m_palette, [this] {
        if (m_palette && m_palette->isVisible()) m_palette->setEntries(commandIndex(true));
    });
}

bool MainWindow::runCommand(const QString& id)
{
    const auto remember = [this, &id] {
        m_paletteRecent.removeAll(id);
        m_paletteRecent.prepend(id);
        while (m_paletteRecent.size() > 8) m_paletteRecent.removeLast();
    };
    if (QAction* a = InputBindings::instance().action(id); a && InputBindings::instance().scope(id).isEmpty()) {
        if (!a->isEnabled()) return false;
        remember();
        a->trigger();
        return true;
    }
    if (id.startsWith("tour_")) {
        if (!m_tours) return false;
        remember();
        m_tours->start(id.mid(5));
        return true;
    }
    if (id.startsWith("settings_page_")) {
        remember();
        openSettingsAt(id.mid(14), {});
        return true;
    }
    // A settings field: its page, scrolled to it
    const QVector<Entry> entries = commandIndex(true);
    const int i = CommandIndex::find(entries, id);
    if (i < 0 || entries[i].page.isEmpty()) return false;
    remember();
    openSettingsAt(entries[i].page, entries[i].field);
    return true;
}

void MainWindow::openSettingsAt(const QString& page, const QString& field)
{
    if (m_settingsOpen) return; // already open (a command search entry from its event loop): not a second one
    // (settingsDialog's own numbering, not the dialog's tab order)
    static const QHash<QString, int> tabs{{"general", 0}, {"ai", 1}, {"templates", 2}, {"timeline", 3}};
    const int tab = tabs.value(page, 0);
    // Never inside the caller's event (an AI command waits for its answer; the palette's choice is still running)
    QTimer::singleShot(0, this, [this, tab, field] { settingsDialog(tab, field); });
}

bool MainWindow::applySetting(const QString& field, const QString& value, QString* error)
{
    // The user's Settings dialog is open: its OK would put its older values back over this change (release review
    // 30.11.) - refused, said why
    if (m_settingsOpen) {
        if (error) *error = "the Settings dialog is open in the app: change it there, or ask again after it is closed";
        return false;
    }
    SettingsDialog dlg(m_aiSettings, this, true);
    prepareSettingsDialog(dlg);
    QWidget* w = dlg.findChild<QWidget*>(field);
    if (!w) {
        if (error) *error = "no settings field " + field;
        return false;
    }
    const Entry e = SettingsIndex::entry(dlg, w);
    if (!SettingsIndex::setValue(w, e, value)) {
        if (error) *error = "cannot set " + field + " to " + value;
        return false;
    }
    applySettingsDialog(dlg);
    return true;
}

bool MainWindow::setCommandValue(const Entry& e, const QString& value, QString* code, QString* error)
{
    const auto fail = [code, error](const char* c, const QString& message) {
        if (code) *code = c;
        if (error) *error = message;
        return false;
    };
    if (QAction* a = InputBindings::instance().action(e.id); a && (e.kind == Kind::Toggle || e.kind == Kind::Action)) {
        if (!a->isEnabled()) return fail("NOT_ALLOWED", e.name + " is not available right now");
        if (a->isCheckable()) {
            if ((value == "on") != a->isChecked()) a->trigger();
        } else if (e.id.startsWith("page_") && !value.isEmpty()) {
            if (!liveShowPage(value)) return fail("NOT_ALLOWED", "the page " + value + " cannot be shown now");
        } else {
            a->trigger();
        }
        return true;
    }
    if (e.kind == Kind::Page) {
        openSettingsAt(e.page, {});
        return true;
    }
    // A settings field (its dialog's object name: the id, unless an action has the same one)
    if (m_autosaveDisabled)
        return fail("TEST_RUN", "this schneidi is a test run: its settings are never changed (nothing was changed)");
    QString why;
    if (m_settingsOpen) // (not a wrong value: the user's dialog is open, applySetting says why)
        return fail("BUSY", "the Settings dialog is open in the app: change it there, or ask again after it is closed");
    if (!applySetting(e.field, value, &why)) return fail("BAD_VALUE", why);
    return true;
}

bool MainWindow::liveSetCommand(const QString& id, const QString& value, QJsonObject* result, QString* code,
                                QString* error)
{
    const auto fail = [code, error](const char* c, const QString& message) {
        if (code) *code = c;
        if (error) *error = message;
        return false;
    };
    const QVector<Entry> entries = commandIndex(true);
    const int i = CommandIndex::find(entries, id);
    if (i < 0) return fail("NOT_FOUND", "no command or setting " + id);
    const Entry& e = entries[i];
    if (!e.settable)
        return fail("NOT_ALLOWED", QString("%1 (%2) is not for an AI to change: the user does it (%3)")
                                       .arg(e.id, e.name, e.where));
    // The value it gets, and the one it had (for undo)
    QString before = e.value, after;
    switch (e.kind) {
    case Kind::Toggle:
        after = CommandIndex::toggleValue(value.isEmpty() ? QStringLiteral("toggle") : value, e.value);
        if (after.isEmpty()) return fail("BAD_VALUE", id + " is a switch: value on, off or toggle (not '" + value + "')");
        break;
    case Kind::Choice: {
        const int c = CommandIndex::choiceIndex(e, value);
        if (c < 0) {
            QStringList values;
            for (const CommandIndex::Choice& ch : e.choices) values << ch.value;
            return fail("BAD_VALUE", QString("%1: value one of %2 (not '%3')").arg(id, values.join(", "), value));
        }
        after = e.choices[c].value;
        break;
    }
    case Kind::Number: {
        bool ok = false;
        const double n = QString(value).replace(',', '.').toDouble(&ok);
        if (!ok || n < e.min || n > e.max)
            return fail("BAD_VALUE", QString("%1: a number from %2 to %3 (not '%4')")
                                         .arg(id, QString::number(e.min), QString::number(e.max), value));
        after = QString::number(n);
        break;
    }
    case Kind::Action:
        if (e.id.startsWith("page_")) {
            before = livePage();
            after = e.id.mid(5);
        }
        break;
    case Kind::Page: break;
    default: return fail("NOT_ALLOWED", id + " is not a switch, a choice, a number or a page");
    }
    const bool changes = (e.kind == Kind::Action && !e.id.startsWith("page_")) || e.kind == Kind::Page || after != before;
    if (changes && !setCommandValue(e, after, code, error)) return false;
    QJsonObject o{{"id", e.id}, {"name", e.name}, {"kind", CommandIndex::kindId(e.kind)}, {"changed", changes}};
    if (!after.isEmpty()) o["value"] = after;
    if (!before.isEmpty() && before != after) o["before"] = before;
    // Undo: the chat's own line (settings are not in the project's history); switches and choices go back, a command
    // that flips runs again, a page goes back to the one before. Opening a settings page has nothing to undo
    if (changes && e.kind != Kind::Page) {
        const int token = m_nextCommandChange++;
        m_commandChanges.insert(token, {e.id, e.name, CommandIndex::kindId(e.kind), before, after});
        o["undo"] = token;
        if (m_chatCommand && m_chat) m_chat->addChange(changeText(e, after), token);
    }
    if (result) *result = o;
    return true;
}

bool MainWindow::undoCommandChange(int token)
{
    auto it = m_commandChanges.find(token);
    if (it == m_commandChanges.end() || it->done) return false;
    const CommandChange c = *it;
    const QVector<Entry> entries = commandIndex(true);
    const int i = CommandIndex::find(entries, c.id);
    if (i < 0) return false;
    Entry e = entries[i];
    QString code, error;
    bool ok = true;
    if (e.kind == Kind::Toggle || e.kind == Kind::Choice || e.kind == Kind::Number) ok = e.value == c.before || setCommandValue(e, c.before, &code, &error);
    else if (c.id.startsWith("page_")) ok = liveShowPage(c.before);
    else if (flipsAgain(c.id)) ok = setCommandValue(e, {}, &code, &error);
    if (!ok) {
        statusBar()->showMessage(T("Nicht rückgängig gemacht: %1").arg(error), 6000);
        return false;
    }
    it->done = true;
    if (m_chat) {
        m_chat->changeUndone(token, T("%1 – rückgängig gemacht").arg(changeText(e, c.after)));
        // The model knows with the next request (it would else take the old state for granted)
        m_chat->addNote(QString("The user undid your change of %1 (%2): it is %3 again.")
                            .arg(c.id, c.name, c.before.isEmpty() ? QString("as before") : c.before));
    }
    return true;
}
