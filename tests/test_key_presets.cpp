// SPDX-License-Identifier: AGPL-3.0-only
// Key presets for people coming from other editors: Premiere Pro and Final Cut Pro on schneidi's actions (keys schneidi's
// own actions lose when the preset takes them, second monitor reachable in every set), the preset stored in
// keybindings.json, a Premiere .kys file (in the layout and key codes Premiere saves) imported as a preset of its own ("9 taken, 3 unknown"), the key settings
// dialog (preset combo, import, the mouse wheel rows with quick sets) and the key trainer (rounds, hits, skip, its keys never fire window actions). The dialog
// and the trainer in English and Russian with a 1.25x font: every button's text fits.
// KEY_PRESETS_DUMP=<dir> saves screenshots.
#include "check.h"

#include "app/InputBindings.h"
#include "app/KeyBindingsDialog.h"
#include "app/KeyTrainer.h"
#include "app/MainWindow.h"
#include "app/Theme.h"
#include "core/Editor.h"
#include "core/Project.h"
#include "core/I18n.h"
#include "engine/Engine.h"

#include <QAction>
#include <QAbstractButton>
#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QSignalSpy>
#include <QSpinBox>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QUndoStack>
#include <algorithm>
#include <clocale>
#include <functional>
#include <memory>

namespace {

QString dumpDir() { return qEnvironmentVariable("KEY_PRESETS_DUMP"); }

QString fixture() { return QDir(Check::testData()).filePath("premiere-shortcuts.kys"); }

QStringList in(const QString& id) { return InputBindings::instance().inputs(id); }

void testReadKys()
{
    QFile f(fixture());
    if (!CHECK(f.open(QIODevice::ReadOnly))) return;
    const auto r = InputBindings::readKys(f.readAll());
    CHECK(r.ok);
    // undo, add edit, play, set in, zoom in, snap, ripple delete (global and timeline), step forward
    CHECK_EQ(r.taken, 9);
    CHECK_EQ(r.unknown, 3); // match frame, pen, help (find has no key: not counted)
    CHECK_EQ(r.dropped, 1); // maximize frame: program monitor only (the loop there is unknown: not counted)
    CHECK_EQ(r.keys.value("split"), QStringList({"D", "Ctrl+K"}));
    CHECK_EQ(r.keys.value("zoom_in"), QStringList({"=", "+"})); // number pad + counts as +
    CHECK_EQ(r.keys.value("snapping"), QStringList({"Shift+N"}));
    CHECK_EQ(r.keys.value("ripple_delete"), QStringList({"Alt+Del", "Alt+Backspace"})); // the timeline's after the global
    CHECK_EQ(r.keys.value("undo"), QStringList({"Ctrl+Z"}));
    CHECK_EQ(r.keys.value("play_pause"), QStringList({"Space"}));
    CHECK_EQ(r.keys.value("mark_in"), QStringList({"I"}));
    CHECK_EQ(r.keys.value("frame_next"), QStringList({"Right"}));
    CHECK(!r.keys.contains("viewer_large"));
    CHECK(!r.keys.contains("find"));

    // Premiere's key codes: characters with the top bit, the number pad with the next one, other keys by number
    const auto key = [](qint64 code, const char* mods = "") {
        const QString item = QString("<item.0 Version=\"1\"><commandname>cmd.edit.undo</commandname>%1"
                                     "<virtualkey>%2</virtualkey></item.0>")
                                 .arg(QString::fromLatin1(mods))
                                 .arg(code);
        const auto r = InputBindings::readKys(
            QString("<PremiereData Version=\"3\"><shortcuts Version=\"5\"><platform>windows</platform>"
                    "<context.global Version=\"1\"><itemcount>1</itemcount>%1</context.global></shortcuts></PremiereData>")
                .arg(item)
                .toUtf8());
        return r.keys.value("undo").value(0);
    };
    CHECK_EQ(key(0x80000047), QString("G"));
    CHECK_EQ(key(qint64(qint32(0x80000047))), QString("G")); // the same code written as a signed number
    CHECK_EQ(key(qint64(qint32(0xC000002B))), QString("+"));
    CHECK_EQ(key(0x80000035, "<modifier.shift>true</modifier.shift>"), QString("Shift+5"));
    CHECK_EQ(key(0x8000002C), QString(","));
    CHECK_EQ(key(0x80000060), QString("`"));
    CHECK_EQ(key(0xC0000037), QString("7")); // number pad 7
    CHECK_EQ(key(0xC000002A), QString("*"));
    CHECK_EQ(key(1), QString("Space"));
    CHECK_EQ(key(2), QString("Backspace"));
    CHECK_EQ(key(4), QString("Return"));
    CHECK_EQ(key(7), QString("F1"));
    CHECK_EQ(key(12), QString("F6"));
    CHECK_EQ(key(18), QString("F12"));
    CHECK_EQ(key(35), QString("Del"));
    CHECK_EQ(key(36), QString("Home"));
    CHECK_EQ(key(39), QString("PgDown"));
    CHECK_EQ(key(42), QString("Left"));
    CHECK_EQ(key(45), QString("Down"));
    CHECK_EQ(key(90), QString()); // no Premiere code (a Windows VK 'Z' is not what Premiere writes)
    CHECK_EQ(key(0x80000041, "<modifier.ctrl>true</modifier.ctrl><modifier.alt>true</modifier.alt>"), QString("Ctrl+Alt+A"));

    // Characters beyond ASCII (a German or French keyboard): the same code scheme, the character itself
    CHECK_EQ(key(0x800000FC), QString(QChar(0xDC))); // ü -> Ü like a -> A
    CHECK_EQ(key(0x800000E9), QString(QChar(0xC9))); // é
    CHECK_EQ(key(0x800000DF), QString(QChar(0xDF))); // ß (no capital)
    CHECK_EQ(key(0x80000080), QString());            // a control character

    // A key schneidi cannot name (Esc, Ins: their codes are in no file seen) on a command schneidi has: not taken,
    // counted and named for the summary; on a command it lacks: unknown
    {
        const auto r = InputBindings::readKys(R"(<PremiereData Version="3"><shortcuts Version="5"><context.global Version="1">
            <item.0 Version="1"><commandname>cmd.edit.undo</commandname><virtualkey>6</virtualkey></item.0>
            <item.1 Version="1"><commandname>cmd.edit.redo</commandname><virtualkey>2147483737</virtualkey></item.1>
            <item.2 Version="1"><commandname>cmd.tools.09pen</commandname><virtualkey>33</virtualkey></item.2>
            <item.3 Version="1"><commandname>cmd.common.setin</commandname><virtualkey>34</virtualkey></item.3>
            </context.global></shortcuts></PremiereData>)");
        CHECK_EQ(r.taken, 1);
        CHECK_EQ(r.unknown, 1);
        CHECK_EQ(r.notTaken, QStringList({"undo", "mark_in"}));
    }

    CHECK(!InputBindings::readKys("not xml at all").ok);
    CHECK(!InputBindings::readKys(R"({"shortcuts": {}})").ok);
    CHECK(!InputBindings::readKys("<html><body>hi</body></html>").ok);
}

// Premiere's contexts: one key may do one thing in the timeline and another one elsewhere. Only the global and the
// timeline context count, the global one wins; a key twice is kept for the first command only
const char* kContexts = R"(<?xml version="1.0" encoding="UTF-8"?>
<PremiereData Version="3"><shortcuts Version="5"><platform>windows</platform>
  <context.timeline Version="1"><itemcount>2</itemcount>
    <item.0 Version="1"><commandname>cmd.common.setin</commandname><modifier.shift>false</modifier.shift><modifier.alt>false</modifier.alt><modifier.ctrl>false</modifier.ctrl><virtualkey>2147483723</virtualkey></item.0>
    <item.1 Version="1"><commandname>cmd.sequence.snap</commandname><modifier.shift>false</modifier.shift><modifier.alt>false</modifier.alt><modifier.ctrl>false</modifier.ctrl><virtualkey>2147483726</virtualkey></item.1>
  </context.timeline>
  <context.global Version="1"><itemcount>2</itemcount>
    <item.0 Version="1"><commandname>cmd.edit.undo</commandname><modifier.shift>false</modifier.shift><modifier.alt>false</modifier.alt><modifier.ctrl>true</modifier.ctrl><virtualkey>2147483738</virtualkey></item.0>
    <item.1 Version="1"><commandname>cmd.sequence.razorateditline</commandname><modifier.shift>false</modifier.shift><modifier.alt>false</modifier.alt><modifier.ctrl>false</modifier.ctrl><virtualkey>2147483723</virtualkey></item.1>
  </context.global>
  <context.project Version="1"><itemcount>2</itemcount>
    <item.0 Version="1"><commandname>cmd.zoom.in</commandname><modifier.shift>false</modifier.shift><modifier.alt>false</modifier.alt><modifier.ctrl>false</modifier.ctrl><virtualkey>2147483726</virtualkey></item.0>
    <item.1 Version="1"><commandname>cmd.tools.09pen</commandname><modifier.shift>false</modifier.shift><modifier.alt>false</modifier.alt><modifier.ctrl>false</modifier.ctrl><virtualkey>2147483728</virtualkey></item.1>
  </context.project>
</shortcuts></PremiereData>
)";

// No two actions of one scope on the same key (the multicam angle keys share Alt+1..9 with the video target tracks
// on purpose: only one of them is enabled at a time)
void checkUniqueKeys(const char* where)
{
    const InputBindings& b = InputBindings::instance();
    QHash<QString, QString> owner;
    for (const InputBindings::Entry& e : b.entries())
        for (const QString& input : b.inputs(e.id)) {
            if (input.isEmpty()) continue;
            const QString key = e.scope + '\n' + input;
            const bool angle = e.id.startsWith("multicam_switch_")
                               && owner.value(key) == "target_video_" + e.id.mid(int(strlen("multicam_switch_")));
            if (owner.contains(key) && !angle)
                Check::report(false, "a key on two actions", __FILE__, __LINE__,
                              QString("%1: %2 on %3 and %4").arg(where, input, owner[key], e.id));
            owner.insert(key, e.id);
        }
}

// A key every common keyboard layout can type without a dead key or AltGr: letters, digits, F keys and named keys
// ([ ] \ ` need AltGr on German, French, Nordic... layouts or sit elsewhere)
bool layoutNeutral(const QString& input)
{
    if (input.isEmpty() || input.startsWith("mouse:")) return false;
    const QKeyCombination k = QKeySequence::fromString(input, QKeySequence::PortableText)[0];
    const int key = k.key();
    const bool plain = (key >= Qt::Key_A && key <= Qt::Key_Z) || (key >= Qt::Key_0 && key <= Qt::Key_9)
                       || (key >= Qt::Key_F1 && key <= Qt::Key_F24) || key >= 0x01000000;
    return plain && !(k.keyboardModifiers().testFlags(Qt::ControlModifier | Qt::AltModifier));
}

// Trim start/end and the alternative split have a second key every layout can type, in every preset (Shift+[ / Shift+]
// and Ctrl+\ cannot be pressed on QWERTZ and most non-US layouts); a keybindings.json from before gets it too
void testLayoutNeutralKeys()
{
    InputBindings& b = InputBindings::instance();
    for (const char* preset : {"standard", "beginner", "premiere", "finalcut", "kdenlive", "shotcut", "vegas", "capcut"}) {
        b.applyPreset(preset);
        for (const char* id : {"trim_start", "trim_end", "split_alt"}) {
            const QStringList keys = in(id);
            Check::report(std::any_of(keys.begin(), keys.end(), layoutNeutral), "no layout-neutral key", __FILE__,
                          __LINE__, QString("%1: %2 has %3").arg(preset, id, keys.join(", ")));
        }
        checkUniqueKeys(preset);
    }
    b.applyPreset("standard");
    CHECK_EQ(in("trim_start"), QStringList({"Shift+[", "Shift+Q"}));
    CHECK_EQ(in("trim_end"), QStringList({"Shift+]", "Shift+W"}));
    CHECK_EQ(in("split_alt"), QStringList({"Ctrl+\\", "Shift+B"}));
    // A file of version 3: the new second keys come in where the slot is empty and the key is free
    {
        QFile f(b.filePath());
        if (CHECK(f.open(QIODevice::WriteOnly)))
            f.write(R"({"version": 3, "shortcuts": {"trim_start": "Shift+[", "trim_end": ["Shift+]", "E"],
                        "split_alt": "Ctrl+\\", "add_marker": "Shift+B"}})");
    }
    b.load();
    CHECK_EQ(in("trim_start"), QStringList({"Shift+[", "Shift+Q"}));
    CHECK_EQ(in("trim_end"), QStringList({"Shift+]", "E"})); // the user's own second key stays
    CHECK_EQ(in("split_alt"), QStringList({"Ctrl+\\", ""})); // Shift+B is the user's marker key
    // The key is free, but the action was unbound on purpose (first slot empty too): it stays without keys
    {
        QFile f(b.filePath());
        if (CHECK(f.open(QIODevice::WriteOnly)))
            f.write(R"({"version": 3, "shortcuts": {"trim_start": "", "trim_end": "Shift+]", "split_alt": "",
                        "add_marker": "M"}})");
    }
    b.load();
    CHECK_EQ(in("trim_start"), QStringList({"", ""}));
    CHECK_EQ(in("trim_end"), QStringList({"Shift+]", "Shift+W"}));
    CHECK_EQ(in("split_alt"), QStringList({"", ""}));
    CHECK(b.action("trim_end")->shortcuts().contains(QKeySequence("Shift+W")));
    b.applyPreset("standard");
}

// A keybindings.json of version 4 with the Kdenlive or Vegas set (review 2026-11-26 M3): their group key (Ctrl+G, G,
// Vegas' U) was on link_clips and moves to the real clip groups; a key the user changed stays
void testGroupKeysMigrated()
{
    InputBindings& b = InputBindings::instance();
    const auto load = [&](const char* json) {
        b.applyPreset("standard");
        QFile f(b.filePath());
        if (CHECK(f.open(QIODevice::WriteOnly))) f.write(json);
        f.close();
        b.load();
    };
    load(R"({"version": 4, "preset": "kdenlive", "shortcuts": {"link_clips": "Ctrl+G"}})");
    CHECK_EQ(in("group_clips").value(0), QString("Ctrl+G"));
    CHECK_EQ(in("ungroup_clips").value(0), QString("Ctrl+Shift+G"));
    CHECK_EQ(in("link_clips").value(0), QString("Ctrl+Alt+L"));
    CHECK(b.action("group_clips")->shortcuts().contains(QKeySequence("Ctrl+G")));
    load(R"({"version": 4, "preset": "vegas", "shortcuts": {"link_clips": "G", "edit_point_type": "U"}})");
    CHECK_EQ(in("group_clips").value(0), QString("G"));
    CHECK_EQ(in("ungroup_clips").value(0), QString("U"));
    CHECK_EQ(in("edit_point_type").value(0), QString());
    // The user's own keys stay: link_clips on another key, Vegas' U given to something else
    load(R"({"version": 4, "preset": "kdenlive", "shortcuts": {"link_clips": "Ctrl+K"}})");
    CHECK_EQ(in("link_clips").value(0), QString("Ctrl+K"));
    CHECK_EQ(in("group_clips").value(0), QString("Ctrl+G"));
    load(R"({"version": 4, "preset": "vegas", "shortcuts": {"link_clips": "G", "edit_point_type": "Shift+U",
             "go_start": "U"}})");
    CHECK_EQ(in("group_clips").value(0), QString("G"));
    CHECK_EQ(in("ungroup_clips").value(0), QString("Ctrl+Shift+G"));
    CHECK_EQ(in("go_start").value(0), QString("U"));
    // Another set (or none) is not touched
    load(R"({"version": 4, "shortcuts": {"link_clips": "Ctrl+G"}})");
    CHECK_EQ(in("link_clips").value(0), QString("Ctrl+G"));
    CHECK_EQ(in("group_clips").value(0), QString()); // Ctrl+G is the user's link key
    b.applyPreset("standard");
}

// The table row of an action in the key dialog
int rowOf(QTableWidget* table, const QString& id)
{
    for (int r = 0; r < table->rowCount(); ++r)
        if (table->item(r, 1)->data(Qt::UserRole).toString() == id) return r;
    return -1;
}

// Captures a key in the dialog like the user: double click on the slot, then the key goes to the capture field
void capture(KeyBindingsDialog& dlg, const QString& id, int slot, const std::function<void(QWidget*)>& press)
{
    auto* table = dlg.findChild<QTableWidget*>();
    const int row = rowOf(table, id);
    if (!CHECK(row >= 0)) return;
    emit table->cellDoubleClicked(row, 2 + slot);
    QWidget* field = table->cellWidget(row, 2 + slot);
    if (!CHECK(field)) return;
    press(field);
    QApplication::processEvents();
}

// A key already used in the same scope: the other action loses it (two actions on one key would both stop working), the
// dialog says so. Files (keybindings.json, a loaded set) with a key twice: the first keeps it, the other loses it
void testDuplicates()
{
    InputBindings& b = InputBindings::instance();
    b.applyPreset("standard");
    CHECK_EQ(in("add_marker").value(0), QString("M"));
    const auto taken = b.setInput("split", 0, "M");
    CHECK_EQ(taken.size(), 1);
    CHECK(taken.value(0).id == "add_marker" && taken.value(0).input == "M");
    CHECK(!in("add_marker").contains("M"));
    CHECK(!b.action("add_marker")->shortcuts().contains(QKeySequence("M")));
    checkUniqueKeys("setInput");
    // A panel's key is no conflict with the window's (Del in the render queue and on the timeline)
    b.setInput("delete", 1, "Del");
    CHECK(in("render_queue_delete").contains("Del"));
    CHECK(!in("delete_alt").contains("Del"));
    // The multicam angle keys share Alt+N with the target tracks on purpose
    b.applyPreset("standard");
    b.setInput("target_video_1", 0, "Alt+1");
    CHECK(in("multicam_switch_1").contains("Alt+1"));

    // In the dialog: the notice line names the key and the action it was taken from
    b.applyPreset("standard");
    {
        KeyBindingsDialog dlg;
        dlg.show();
        auto* notice = dlg.findChild<QLabel*>("key_taken_notice");
        if (!CHECK(notice)) return;
        CHECK(!notice->isVisibleTo(&dlg));
        capture(dlg, "split", 1, [](QWidget* f) { QTest::keyClick(f, Qt::Key_M); });
        CHECK_EQ(in("split").value(1), QString("M"));
        CHECK(!in("add_marker").contains("M"));
        CHECK(notice->isVisibleTo(&dlg));
        CHECK(notice->text().contains("M"));
        CHECK(notice->text().contains(QString(b.action("add_marker")->text()).remove('&')));
    }

    // A file with a key twice
    QTemporaryDir tmp;
    const QString path = QDir(tmp.path()).filePath("set.json");
    const auto write = [&](const QByteArray& json) {
        QFile f(path);
        if (CHECK(f.open(QIODevice::WriteOnly))) f.write(json);
    };
    write(R"({"version": 3, "shortcuts": {"split": "M"}})"); // add_marker keeps its default M: the file's wins
    QString error;
    CHECK(b.importSet(path, &error));
    CHECK_EQ(in("split").value(0), QString("M"));
    CHECK(!in("add_marker").contains("M"));
    checkUniqueKeys("importSet");
    write(R"({"version": 3, "shortcuts": {"split": "M", "add_marker": "M"}})");
    CHECK(b.importSet(path, &error));
    CHECK((in("split").value(0) == "M") != (in("add_marker").value(0) == "M"));
    checkUniqueKeys("importSet both");
    // keybindings.json edited by hand
    {
        QFile f(b.filePath());
        if (CHECK(f.open(QIODevice::WriteOnly)))
            f.write(R"({"version": 3, "shortcuts": {"split": "M", "add_marker": "M", "mark_in": "M"}})");
    }
    b.load();
    checkUniqueKeys("load");
    b.applyPreset("standard");
}

// A key event as the platform delivers it: Qt key, modifiers, text and the native codes (X11/Wayland: xkb key code =
// evdev code + 8 and keysym; Windows: scan code and virtual key)
void sendKey(QWidget* w, int key, Qt::KeyboardModifiers mods, const QString& text, quint32 scanCode, quint32 virtualKey)
{
    QKeyEvent press(QEvent::KeyPress, key, mods, scanCode, virtualKey, 0, text);
    QApplication::sendEvent(w, &press);
}

// Capturing in the dialog under other keyboard layouts: a Russian layout gives the Latin key of the same physical key
// (the one shortcuts match), Windows' AltGr (= Ctrl+Alt there) is not taken as Ctrl+Alt
void testCaptureLayouts()
{
    InputBindings& b = InputBindings::instance();
    b.applyPreset("standard");
    KeyBindingsDialog dlg;
    dlg.show();
    // Russian: the key that is A on a US keyboard gives "Ф" (X11 key code 38, Windows VK_A)
    capture(dlg, "add_marker", 1, [](QWidget* f) { sendKey(f, 0x0424, Qt::NoModifier, QString(QChar(0x0444)), 38, 0x41); });
    CHECK_EQ(in("add_marker").value(1), QString("A"));
    capture(dlg, "add_marker", 1,
            [](QWidget* f) { sendKey(f, 0x0421, Qt::ControlModifier, QString(), 54, 0x43); }); // Ctrl+С = Ctrl+C key
    CHECK_EQ(in("add_marker").value(1), QString("Ctrl+C"));
    // Latin letters of other layouts stay as they are (German Ü, French É)
    capture(dlg, "add_marker", 1, [](QWidget* f) { sendKey(f, Qt::Key_Udiaeresis, Qt::NoModifier, "ü", 34, 0xBA); });
    CHECK_EQ(in("add_marker").value(1), QString(QChar(0xDC)));
    // A real Ctrl+Alt combination stays one
    capture(dlg, "add_marker", 1,
            [](QWidget* f) { sendKey(f, Qt::Key_J, Qt::ControlModifier | Qt::AltModifier, QString(), 44, 0x4A); });
    CHECK_EQ(in("add_marker").value(1), QString("Ctrl+Alt+J"));
    b.applyPreset("standard");

    // The native codes of each platform (whichever this one is)
    using N = InputBindings::NativeKeys;
    const auto key = [](N native, int qtKey, Qt::KeyboardModifiers mods, const QString& text, quint32 scan, quint32 vk,
                        quint32 nativeMods = 0) {
        QKeyEvent e(QEvent::KeyPress, qtKey, mods, scan, vk, nativeMods, text);
        return QKeySequence(InputBindings::bindingKey(&e, native)).toString(QKeySequence::PortableText);
    };
    CHECK_EQ(key(N::Windows, 0x0424, {}, QString(QChar(0x0444)), 0x1E, 0x41), QString("A")); // VK_A
    CHECK_EQ(key(N::Xkb, 0x0424, {}, QString(QChar(0x0444)), 38, 0x6c6), QString("A"));      // key code 38
    CHECK_EQ(key(N::Xkb, 0x0417, Qt::ShiftModifier, QString(QChar(0x0417)), 33, 0x6fa), QString("Shift+P"));
    CHECK_EQ(key(N::Xkb, 0x03A9, {}, QString(QChar(0x03C9)), 55, 0x7f9), QString("V")); // Greek omega on the V key
    CHECK_EQ(key(N::Xkb, Qt::Key_Udiaeresis, {}, "ü", 34, 0xfc), QString(QChar(0xDC)));
    // Windows AltGr (left Ctrl + right Alt) typing "[" (German AltGr+8): "[", not Ctrl+Alt+[
    const auto ctrlAlt = Qt::ControlModifier | Qt::AltModifier;
    CHECK_EQ(key(N::Windows, Qt::Key_BracketLeft, ctrlAlt, "[", 0x09, 0x38, 0x42), QString("["));
    CHECK_EQ(key(N::Windows, Qt::Key_At, ctrlAlt, "@", 0x10, 0x51, 0x42), QString("@")); // AltGr+Q
    // Both Ctrl and Alt held by the user (no character): stays
    CHECK_EQ(key(N::Windows, Qt::Key_J, ctrlAlt, QString(), 0x24, 0x4A, 0x06), QString("Ctrl+Alt+J"));
    // X11/Wayland: AltGr is a level shift there, a Ctrl+Alt+digit with text stays
    CHECK_EQ(key(N::Xkb, Qt::Key_1, ctrlAlt, "1", 10, 0x31, 0x0c), QString("Ctrl+Alt+1"));
    CHECK_EQ(key(N::Xkb, Qt::Key_Backtab, Qt::ShiftModifier, QString(), 23, 0xfe20), QString("Shift+Tab"));

    // Panel and scoped actions check keys themselves (matches): the same mapping there, so a key captured as "A" works
    // under the Russian layout too (key code 38 on X11/Wayland, VK_A on Windows)
    QAction panel;
    panel.setShortcut(QKeySequence("A"));
    QKeyEvent ef(QEvent::KeyPress, 0x0424, Qt::NoModifier, 38, 0x41, 0, QString(QChar(0x0444)));
    CHECK(InputBindings::matches(&panel, &ef));
    QKeyEvent other(QEvent::KeyPress, 0x0412, Qt::NoModifier, 55, 0x44, 0, QString(QChar(0x0432))); // В on V / D
    CHECK(!InputBindings::matches(&panel, &other));
#ifdef Q_OS_WIN
    panel.setShortcut(QKeySequence("["));
    QKeyEvent altGr(QEvent::KeyPress, Qt::Key_BracketLeft, Qt::ControlModifier | Qt::AltModifier, 0x09, 0x38, 0x42, "[");
    CHECK(InputBindings::matches(&panel, &altGr));
#endif
}

// Esc can be bound: capturing takes it like any key (cancel = click elsewhere or the small cancel button). On a window
// action it is marked as a conflict: Esc also ends the large viewer and a voice-over take
void testCaptureEscape()
{
    InputBindings& b = InputBindings::instance();
    b.applyPreset("standard");
    KeyBindingsDialog dlg;
    dlg.show();
    auto* table = dlg.findChild<QTableWidget*>();
    // Alt+1..8 are shared on purpose (target track and multicam angle): no conflict mark on either
    for (const char* id : {"target_video_1", "multicam_switch_1"})
        if (const int row = rowOf(table, id); CHECK(row >= 0)) {
            CHECK_EQ(table->item(row, 2)->text(), InputBindings::inputText("Alt+1"));
            CHECK(table->item(row, 2)->foreground().color() != Theme::warning);
        }
    capture(dlg, "deselect", 1, [](QWidget* f) { QTest::keyClick(f, Qt::Key_Escape); });
    CHECK_EQ(in("deselect").value(1), QString("Esc"));
    const int row = rowOf(table, "deselect");
    if (CHECK(row >= 0)) {
        QTableWidgetItem* item = table->item(row, 3);
        CHECK(item->foreground().color() == Theme::warning);
        CHECK(!item->toolTip().isEmpty());
    }
    // The cancel button: nothing changes
    capture(dlg, "deselect", 0, [](QWidget* f) {
        auto* cancel = f->findChild<QAbstractButton*>("key_capture_cancel");
        if (CHECK(cancel)) cancel->click();
    });
    CHECK(!table->cellWidget(rowOf(table, "deselect"), 2));
    CHECK_EQ(in("deselect").value(1), QString("Esc"));
    b.applyPreset("standard");
}

// Showing the dialog compares with the preset (presetInputs on a copy): an own preset with a key twice must not put
// the preset's keys onto the real actions while the table shows the user's
void testPresetPreviewKeepsActions()
{
    InputBindings& b = InputBindings::instance();
    QDir().mkpath(InputBindings::customPresetDir());
    {
        QFile f(QDir(InputBindings::customPresetDir()).filePath("dup.json"));
        if (CHECK(f.open(QIODevice::WriteOnly)))
            f.write(R"({"version": 4, "shortcuts": {"split": "M", "add_marker": "M"}})");
    }
    b.applyPreset("custom:dup");
    b.setInputs("split", {"Ctrl+B", ""});
    b.setInputs("add_marker", {"K", ""});
    const auto shortcutsOf = [&](const char* id) { return b.action(id)->shortcuts(); };
    {
        KeyBindingsDialog dlg;
        dlg.show();
        QApplication::processEvents();
    }
    CHECK_EQ(in("add_marker"), QStringList({"K", ""}));
    CHECK_EQ(shortcutsOf("add_marker"), QList<QKeySequence>({QKeySequence("K")}));
    CHECK_EQ(shortcutsOf("split"), QList<QKeySequence>({QKeySequence("Ctrl+B")}));
    QFile::remove(QDir(InputBindings::customPresetDir()).filePath("dup.json"));
    b.applyPreset("standard");
}

void testKysContexts()
{
    const auto r = InputBindings::readKys(kContexts);
    CHECK(r.ok);
    CHECK_EQ(r.keys.value("split"), QStringList({"K"})); // global before the timeline's K
    CHECK(!r.keys.contains("mark_in"));
    CHECK_EQ(r.keys.value("snapping"), QStringList({"N"}));
    CHECK(!r.keys.contains("zoom_in")); // only in the project panel there
    CHECK_EQ(r.taken, 3);
    CHECK_EQ(r.unknown, 0); // the pen in another panel is not counted at all
    CHECK_EQ(r.dropped, 2);

    // Imported: one action per key, the summary says what was left out
    InputBindings& b = InputBindings::instance();
    b.applyPreset("standard");
    QTemporaryDir tmp;
    const QString path = QDir(tmp.path()).filePath("contexts.kys");
    QFile f(path);
    if (!CHECK(f.open(QIODevice::WriteOnly))) return;
    f.write(kContexts);
    f.close();
    KeyBindingsDialog dlg;
    auto* summary = dlg.findChild<QLabel*>("key_import_summary");
    if (!CHECK(summary && dlg.importFile(path))) return;
    CHECK(summary->text().contains(T("%1 Tasten weggelassen (nur für ein anderes Premiere-Fenster oder schon "
                                     "von einem anderen Befehl belegt).").arg(2)));
    CHECK_EQ(in("split"), QStringList({"K", ""}));
    CHECK(!in("mark_in").contains("K"));
    checkUniqueKeys("contexts.kys");
    for (const char* preset : {"standard", "beginner", "premiere", "finalcut", "kdenlive", "shotcut", "vegas", "capcut"}) {
        b.applyPreset(preset);
        checkUniqueKeys(preset);
    }
    b.applyPreset("standard");
}

void testPresets()
{
    InputBindings& b = InputBindings::instance();
    const QStringList ids = InputBindings::presetIds();
    for (const char* id : {"standard", "beginner", "premiere", "finalcut", "kdenlive", "shotcut", "vegas", "capcut"}) CHECK(ids.contains(id));
    CHECK_EQ(InputBindings::presetName("premiere"), QString("Premiere Pro"));
    CHECK_EQ(InputBindings::presetName("finalcut"), QString("Final Cut Pro"));
    CHECK_EQ(InputBindings::presetName("kdenlive"), QString("Kdenlive"));
    CHECK_EQ(InputBindings::presetName("shotcut"), QString("Shotcut"));
    CHECK_EQ(InputBindings::presetName("vegas"), QString("Vegas Pro"));
    CHECK_EQ(InputBindings::presetName("capcut"), QString("CapCut"));

    // The second monitor stays reachable in every set
    for (const QString& id : ids) {
        b.applyPreset(id);
        CHECK(!b.current("viewer_second_screen").isEmpty());
        CHECK_EQ(b.currentPreset(), id);
    }

    b.applyPreset("premiere");
    CHECK_EQ(in("split").value(0), QString("Ctrl+K"));
    CHECK_EQ(in("split").value(1), QString());
    CHECK_EQ(in("nav_back").value(0), QString("mouse:back")); // the default side buttons stay
    CHECK_EQ(in("tool_blade").value(0), QString("C"));
    CHECK_EQ(in("tool_select").value(0), QString("V"));
    CHECK_EQ(in("mark_in").value(0), QString("I"));
    CHECK_EQ(in("insert_clip").value(0), QString(","));
    CHECK_EQ(in("snapping").value(0), QString("S"));
    CHECK_EQ(in("zoom_in").value(0), QString("="));
    CHECK_EQ(in("viewer_second_screen").value(0), QString("Ctrl+Shift+F"));
    // schneidi's own actions keep their key while it is free, else they have none
    CHECK_EQ(in("select_edit_point"), QStringList({"", ""}));    // V = Selection Tool
    CHECK_EQ(in("grade_prev"), QStringList({"", ""}));           // = zooms
    CHECK_EQ(in("show_timeline"), QStringList({"", ""}));        // Q = Ripple Trim Previous
    CHECK_EQ(in("import_timeline"), QStringList({"", ""}));      // Ctrl+Shift+I clears the in point
    CHECK_EQ(in("curve_editor").value(0), QString("Shift+C"));   // free: stays
    CHECK_EQ(in("group_clips").value(0), QString("Ctrl+G"));     // Group / Ungroup
    CHECK_EQ(in("ungroup_clips").value(0), QString("Ctrl+Shift+G"));
    CHECK_EQ(in("color_bypass").value(0), QString("Shift+D"));
    // Takes effect on the actions right away
    CHECK(b.action("split")->shortcuts().contains(QKeySequence("Ctrl+K")));
    CHECK(b.action("select_edit_point")->shortcuts().isEmpty());

    b.applyPreset("finalcut");
    CHECK_EQ(in("split").value(0), QString("Ctrl+B"));
    CHECK_EQ(in("ripple_delete").value(0), QString("Backspace"));
    CHECK_EQ(in("delete").value(0), QString("Shift+Backspace"));
    CHECK_EQ(in("insert_clip").value(0), QString("W"));
    CHECK_EQ(in("overwrite_clip").value(0), QString("D"));
    CHECK_EQ(in("toggle_enabled").value(0), QString("V"));
    CHECK_EQ(in("viewer_full_screen").value(0), QString("Ctrl+Shift+F"));
    CHECK_EQ(in("viewer_second_screen").value(0), QString("Ctrl+F12"));
    CHECK_EQ(in("select_edit_point"), QStringList({"", ""}));

    // The preset is remembered in the file (optional field) and comes back with load()
    QFile f(b.filePath());
    if (CHECK(f.open(QIODevice::ReadOnly)))
        CHECK_EQ(QJsonDocument::fromJson(f.readAll()).object().value("preset").toString(), QString("finalcut"));
    f.close();
    b.load();
    CHECK_EQ(b.currentPreset(), QString("finalcut"));

    // presetInputs is a dry run: neither the actions nor the current set change
    const auto premiere = b.presetInputs("premiere");
    CHECK_EQ(premiere.value("split").value(0), QString("Ctrl+K"));
    CHECK_EQ(in("split").value(0), QString("Ctrl+B"));
    CHECK(b.action("split")->shortcuts().contains(QKeySequence("Ctrl+B")));
    CHECK_EQ(b.currentPreset(), QString("finalcut"));

    b.applyPreset("standard");
    CHECK_EQ(in("split").value(0), QString("Ctrl+B"));
    CHECK_EQ(in("select_edit_point").value(0), QString("V"));

    // The editors' own sets with their wheel (the same as the wheel's quick sets; Shotcut's is CapCut's)
    const auto wheelIs = [&](const char* id) {
        Check::report(b.currentWheelPreset() == id, "wheel of the preset", __FILE__, __LINE__, b.currentWheelPreset());
    };
    b.applyPreset("kdenlive");
    CHECK_EQ(in("split").value(0), QString("Shift+R"));
    CHECK_EQ(in("split_on_tracks").value(0), QString("Ctrl+Shift+R"));
    CHECK_EQ(in("tool_blade").value(0), QString("X"));
    CHECK_EQ(in("tool_select").value(0), QString("S"));
    CHECK_EQ(in("insert_clip").value(0), QString("V"));
    CHECK_EQ(in("overwrite_clip").value(0), QString("B"));
    CHECK_EQ(in("add_marker").value(0), QString("G"));
    CHECK_EQ(in("marker_next").value(0), QString("Ctrl+Right"));
    CHECK_EQ(in("edit_prev").value(0), QString("Alt+Left"));
    CHECK_EQ(in("go_start"), QStringList({"Ctrl+Home", "Home"}));
    CHECK_EQ(in("trim_start").value(0), QString("("));
    CHECK_EQ(in("trim_start").value(1), QString("Shift+Q")); // the layout-neutral second key stays
    CHECK_EQ(in("viewer_full_screen").value(0), QString("F11"));
    CHECK_EQ(in("app_full_screen").value(0), QString("Ctrl+Shift+F"));
    CHECK_EQ(in("viewer_second_screen").value(0), QString("Ctrl+F12"));
    CHECK(b.wheelAction(Qt::ControlModifier) == WheelAction::Zoom);
    wheelIs("kdenlive");
    CHECK(b.action("split")->shortcuts().contains(QKeySequence("Shift+R")));

    b.applyPreset("shotcut");
    CHECK_EQ(in("split").value(0), QString("S"));
    CHECK_EQ(in("split_on_tracks").value(0), QString("Shift+S"));
    CHECK_EQ(in("append_at_end").value(0), QString("A"));
    CHECK_EQ(in("replace_clip").value(0), QString("R"));
    CHECK_EQ(in("ripple_delete"), QStringList({"X", "Shift+Del"}));
    CHECK_EQ(in("delete"), QStringList({"Z", "Backspace"}));
    CHECK_EQ(in("snapping").value(0), QString("Ctrl+P"));
    CHECK_EQ(in("deselect").value(0), QString("Ctrl+D"));
    CHECK_EQ(in("second_next").value(0), QString("PgDown"));
    CHECK_EQ(in("zoom_fit").value(0), QString("0"));
    CHECK_EQ(in("marker_next").value(0), QString(">"));
    CHECK_EQ(in("page_deliver").value(0), QString("Ctrl+E"));
    CHECK_EQ(in("tool_select"), QStringList({"", ""})); // A appends there
    CHECK(b.wheelAction(Qt::NoModifier) == WheelAction::ScrollHorizontal);
    wheelIs("capcut");

    b.applyPreset("vegas");
    CHECK_EQ(in("split").value(0), QString("S"));
    CHECK_EQ(in("snapping").value(0), QString("F8"));
    CHECK_EQ(in("zoom_in").value(0), QString("Up"));
    CHECK_EQ(in("zoom_out").value(0), QString("Down"));
    CHECK_EQ(in("edit_prev").value(0), QString("Ctrl+Alt+Left"));
    CHECK_EQ(in("marker_prev").value(0), QString("Ctrl+Left"));
    CHECK_EQ(in("frame_prev"), QStringList({"Alt+Left", "Left"}));
    CHECK_EQ(in("play_pause"), QStringList({"Space", "Return"}));
    CHECK_EQ(in("trim_end"), QStringList({"Alt+]", "Shift+W"}));
    CHECK_EQ(in("group_clips").value(0), QString("G")); // Group selected events (a real group since 0.27)
    CHECK_EQ(in("ungroup_clips").value(0), QString("U"));
    CHECK_EQ(in("link_clips").value(0), QString("Ctrl+Alt+L")); // schneidi's own, free there
    CHECK_EQ(in("loop_inout").value(0), QString("Q"));
    CHECK_EQ(in("show_timeline"), QStringList({"", ""})); // Q loops there
    CHECK(b.wheelAction(Qt::NoModifier) == WheelAction::Zoom);
    wheelIs("vegas");

    b.applyPreset("capcut");
    CHECK_EQ(in("split").value(0), QString("Ctrl+B"));
    CHECK_EQ(in("split_on_tracks").value(0), QString("Ctrl+Shift+B"));
    CHECK_EQ(in("trim_start"), QStringList({"Q", "Shift+Q"}));
    CHECK_EQ(in("trim_end"), QStringList({"W", "Shift+W"}));
    CHECK_EQ(in("tool_select").value(0), QString("A"));
    CHECK_EQ(in("tool_blade").value(0), QString("B"));
    CHECK_EQ(in("zoom_fit").value(0), QString("Shift+Z"));
    CHECK_EQ(in("linked_selection").value(0), QString("~"));
    CHECK_EQ(in("page_deliver").value(0), QString("Ctrl+E"));
    CHECK_EQ(in("viewer_full_screen").value(0), QString("Ctrl+Shift+F"));
    CHECK_EQ(in("viewer_second_screen").value(0), QString("Ctrl+F12"));
    CHECK(b.wheelAction(Qt::ControlModifier) == WheelAction::Zoom);
    wheelIs("capcut");
    // Back to standard: its keys and wheel again
    b.applyPreset("standard");
    CHECK_EQ(in("split").value(0), QString("Ctrl+B"));
    wheelIs("standard");

    // KEY_PRESETS_LIST=1: which keys schneidi's actions lose per preset (for the docs)
    if (qEnvironmentVariableIsSet("KEY_PRESETS_LIST"))
        for (const char* preset : {"premiere", "finalcut", "kdenlive", "shotcut", "vegas", "capcut"}) {
            const auto set = b.presetInputs(preset);
            for (const auto& e : b.entries())
                for (int s = 0; s < InputBindings::kSlots; ++s) {
                    const QString was = b.defaultInputs(e.id)[s], now = set.value(e.id).value(s);
                    if (!was.isEmpty() && now.isEmpty())
                        std::printf("%s: %s loses %s\n", preset, qPrintable(e.id), qPrintable(was));
                }
        }
}

void testImport()
{
    InputBindings& b = InputBindings::instance();
    b.applyPreset("standard");
    KeyBindingsDialog dlg;
    auto* combo = dlg.findChild<QComboBox*>("key_preset");
    auto* summary = dlg.findChild<QLabel*>("key_import_summary");
    if (!CHECK(combo && summary)) return;
    CHECK_EQ(combo->currentData().toString(), QString("standard"));
    CHECK(dlg.importFile(fixture()));
    const QString id = "custom:premiere-shortcuts";
    CHECK_EQ(b.currentPreset(), id);
    CHECK(InputBindings::presetIds().contains(id));
    CHECK_EQ(combo->currentData().toString(), id);
    CHECK(combo->findData(id) >= 0);
    CHECK(summary->text().contains("9") && summary->text().contains("3"));
    CHECK_EQ(in("split"), QStringList({"D", "Ctrl+K"}));   // both keys of the file, no side button
    CHECK_EQ(in("snapping"), QStringList({"Shift+N", ""}));
    CHECK_EQ(in("ripple_delete"), QStringList({"Alt+Del", "Alt+Backspace"}));
    CHECK_EQ(in("play_pause").value(0), QString("Space"));
    CHECK_EQ(in("tool_blade").value(0), QString("C")); // not in the file: Premiere's
    CHECK_EQ(in("toggle_enabled").value(0), QString("Shift+E"));

    // A preset of its own: another set and back
    b.applyPreset("standard");
    CHECK_EQ(in("split").value(0), QString("Ctrl+B"));
    b.applyPreset(id);
    CHECK_EQ(in("split"), QStringList({"D", "Ctrl+K"}));
    CHECK_EQ(b.currentPreset(), id);

    // Not a shortcut file: an error, the set stays
    QTemporaryDir tmp;
    const QString junk = QDir(tmp.path()).filePath("junk.kys");
    QFile j(junk);
    j.open(QIODevice::WriteOnly);
    j.write("<html/>");
    j.close();
    QString error;
    CHECK(b.importKys(junk, nullptr, &error).isEmpty());
    CHECK(!error.isEmpty());
    CHECK_EQ(b.currentPreset(), id);
    // The preset file cannot be written (a folder in its place): an error, the set in memory stays as it was
    {
        const QStringList split = in("split");
        QDir(InputBindings::customPresetDir()).mkpath("blocked.json");
        const QString blocked = QDir(tmp.path()).filePath("blocked.kys");
        QFile::copy(fixture(), blocked);
        error.clear();
        CHECK(b.importKys(blocked, nullptr, &error).isEmpty());
        CHECK(!error.isEmpty());
        CHECK_EQ(b.currentPreset(), id);
        CHECK_EQ(in("split"), split);
        CHECK_EQ(in("tool_blade").value(0), QString("C"));
        QFile set(b.filePath());
        if (CHECK(set.open(QIODevice::ReadOnly)))
            CHECK_EQ(QJsonDocument::fromJson(set.readAll()).object().value("preset").toString(), id);
        b.load(); // what the file has, which must be the same
        CHECK_EQ(b.currentPreset(), id);
        CHECK_EQ(in("split"), split);
        QDir(InputBindings::customPresetDir()).rmdir("blocked.json");
    }
    // Names Windows cannot have as a file: made safe
    for (const auto& [file, want] : {std::pair<QString, QString>{"con.kys", "con_"}, {"LPT1.old.kys", "LPT1_.old"},
                                     {"set. .kys", "set"}, {"console.kys", "console"}}) {
        const QString p = QDir(tmp.path()).filePath(file);
        QFile::copy(fixture(), p);
        error.clear();
        CHECK_EQ(b.importKys(p, nullptr, &error), "custom:" + want);
        CHECK(QFileInfo::exists(QDir(InputBindings::customPresetDir()).filePath(want + ".json")));
    }
    b.applyPreset(id);
    // Larger than any shortcut file (5 MB): refused before reading
    const QString huge = QDir(tmp.path()).filePath("huge.kys");
    QFile h(huge);
    if (CHECK(h.open(QIODevice::WriteOnly))) {
        h.write("<PremiereData><shortcuts>");
        h.resize(6 * 1024 * 1024);
        h.close();
    }
    error.clear();
    CHECK(b.importKys(huge, nullptr, &error).isEmpty());
    CHECK_EQ(error, T("Die Datei ist zu groß für eine Tastenbelegung."));
    CHECK_EQ(b.currentPreset(), id);
    // Keys schneidi cannot read: the summary names the functions that did not get theirs
    {
        const QString odd = QDir(tmp.path()).filePath("odd.kys");
        QFile o(odd);
        if (CHECK(o.open(QIODevice::WriteOnly)))
            o.write(R"(<PremiereData Version="3"><shortcuts Version="5"><context.global Version="1">
                <item.0 Version="1"><commandname>cmd.edit.undo</commandname><virtualkey>6</virtualkey></item.0>
                <item.1 Version="1"><commandname>cmd.edit.redo</commandname><virtualkey>2147483737</virtualkey></item.1>
                </context.global></shortcuts></PremiereData>)");
        o.close();
        KeyBindingsDialog dlg;
        auto* summary = dlg.findChild<QLabel*>("key_import_summary");
        if (CHECK(summary && dlg.importFile(odd))) {
            CHECK(summary->text().contains(T("%1 nicht übernommen (Taste nicht lesbar): %2")
                                               .arg(1)
                                               .arg(QString(b.action("undo")->text()).remove('&'))));
        }
    }
    b.applyPreset("standard");
}

QKeyCombination comboOf(const QString& input)
{
    return QKeySequence::fromString(input, QKeySequence::PortableText)[0];
}

void press(QWidget* w, const QString& input)
{
    const QKeyCombination k = comboOf(input);
    QTest::keyClick(w, k.key(), k.keyboardModifiers());
    QApplication::processEvents();
}

// Esc bound to a window action: while the large viewer is on, its Esc wins (the action gives up Esc for that time,
// two enabled Esc shortcuts would be ambiguous and neither would fire); afterwards the action has it again
void testEscapeModesWin(MainWindow& w)
{
    InputBindings& b = InputBindings::instance();
    b.applyPreset("standard");
    b.setInputs("deselect", {"Ctrl+Shift+A", "Esc"});
    QAction* deselect = b.action("deselect");
    QAction* large = b.action("viewer_large");
    if (!CHECK(deselect && large)) return;
    CHECK(deselect->shortcuts().contains(QKeySequence(Qt::Key_Escape)));
    large->trigger();
    QApplication::processEvents();
    CHECK(large->isChecked());
    CHECK(!deselect->shortcuts().contains(QKeySequence(Qt::Key_Escape)));
    CHECK(deselect->shortcuts().contains(QKeySequence("Ctrl+Shift+A")));
    CHECK_EQ(in("deselect"), QStringList({"Ctrl+Shift+A", "Esc"})); // the binding itself stays
    w.activateWindow();
    if (QTest::qWaitForWindowActive(&w)) {
        QTest::keyClick(&w, Qt::Key_Escape);
        QApplication::processEvents();
        CHECK(!large->isChecked());
    } else {
        large->trigger();
    }
    QApplication::processEvents();
    CHECK(!large->isChecked());
    CHECK(deselect->shortcuts().contains(QKeySequence(Qt::Key_Escape)));
    b.applyPreset("standard");
}

// Ctrl+Z in a text field with nothing of its own to undo goes to the edit history (click test 2026-11-26 F8: after
// Ctrl+G with the focus in the Inspector's title box, Ctrl+Z did nothing); with own edits the field undoes them
void testFieldUndo(MainWindow& w)
{
    InputBindings::instance().applyPreset("standard");
    Editor* editor = w.editor();
    QUndoStack* undo = editor->project()->undoStack();
    auto* line = new QLineEdit(w.centralWidget());
    line->show();
    w.activateWindow();
    if (!QTest::qWaitForWindowActive(&w)) {
        std::printf("       (no active window: field undo not tried)\n");
        delete line;
        return;
    }
    editor->project()->edit("test step", [](Timeline& tl) { tl.markIn = 5; });
    const int before = undo->index();
    line->setFocus();
    QApplication::processEvents();
    if (!CHECK(line->hasFocus())) {
        delete line;
        return;
    }
    press(line, "Ctrl+Z"); // nothing typed: the edit's undo
    CHECK_EQ(undo->index(), before - 1);
    press(line, "Ctrl+Shift+Z"); // and redo
    CHECK_EQ(undo->index(), before);
    QTest::keyClicks(line, "ab");
    press(line, "Ctrl+Z"); // typed: the field's own undo first
    CHECK_EQ(undo->index(), before);
    CHECK(line->text().isEmpty());
    press(line, "Ctrl+Z"); // then the history again
    CHECK_EQ(undo->index(), before - 1);
    // Redo mirrors that: the history's step comes back, not the field's stale "ab" (click test round 2, G)
    press(line, "Ctrl+Shift+Z");
    CHECK_EQ(undo->index(), before);
    CHECK(line->text().isEmpty());
    press(line, "Ctrl+Z");
    CHECK_EQ(undo->index(), before - 1);
    delete line;
    // A spin box (the Inspector's number fields): the same (review 2026-11-26 round 2, finding 7)
    undo->redo();
    auto* spin = new QSpinBox(w.centralWidget());
    spin->show();
    spin->setFocus();
    QApplication::processEvents();
    if (CHECK(spin->hasFocus())) {
        press(spin, "Ctrl+Z");
        CHECK_EQ(undo->index(), before - 1);
    }
    delete spin;
}

void testTrainer(MainWindow& w)
{
    InputBindings& b = InputBindings::instance();
    for (const QString& preset : {QString("standard"), QString("premiere"), QString("finalcut")}) {
        b.applyPreset(preset);
        CHECK(KeyTrainer::candidates().size() >= KeyTrainer::kRounds);
    }
    b.applyPreset("premiere");
    auto* t = new KeyTrainer(&w, 42);
    t->show();
    t->activateWindow();
    t->setFocus();
    QApplication::processEvents();
    CHECK_EQ(t->round(), 0);
    CHECK(!t->currentId().isEmpty());

    // Window actions stay quiet while the card has the focus (Space does not play)
    QSignalSpy played(b.action("play_pause"), &QAction::triggered);
    QSignalSpy split(b.action("split"), &QAction::triggered);

    // Round 1: a wrong key first (no hit), then the right one
    const QString first = t->currentId();
    press(t, "F7");
    CHECK_EQ(t->round(), 0);
    press(t, b.inputs(first).value(0));
    CHECK_EQ(t->round(), 1);
    CHECK_EQ(t->hits(), 0);
    // Round 2 skipped
    t->findChild<QPushButton*>("trainer_skip")->click();
    CHECK_EQ(t->round(), 2);
    // The rest right on the first try
    while (!t->finished()) {
        const QString id = t->currentId();
        QString key;
        for (const QString& k : b.inputs(id))
            if (!k.isEmpty() && InputBindings::inputMouseButton(k) == Qt::NoButton) {
                key = k;
                break;
            }
        if (!CHECK(!key.isEmpty())) break;
        const int round = t->round();
        press(t, key);
        if (!CHECK_EQ(t->round(), round + 1)) break;
    }
    CHECK(t->finished());
    CHECK_EQ(t->hits(), KeyTrainer::kRounds - 2);
    CHECK_EQ(played.count(), 0);
    CHECK_EQ(split.count(), 0);
    CHECK(!t->findChild<QPushButton*>("trainer_skip")->isVisible());
    CHECK(t->findChild<QPushButton*>("trainer_again")->isVisible());
    t->findChild<QPushButton*>("trainer_again")->click();
    CHECK_EQ(t->round(), 0);
    CHECK_EQ(t->hits(), 0);
    // A symbol that needs Shift on the keyboard (a German "=" is Shift+0): right with Shift too
    const QString asked = t->currentId();
    const QStringList kept = b.inputs(asked);
    b.setInputs(asked, {"=", ""});
    QTest::keyClick(t, Qt::Key_Equal, Qt::ShiftModifier);
    QApplication::processEvents();
    CHECK_EQ(t->round(), 1);
    CHECK_EQ(t->hits(), 1);
    b.setInputs(asked, kept);
    // ... but a letter with Shift is another key
    b.setInputs(t->currentId(), {"K", ""});
    QTest::keyClick(t, Qt::Key_K, Qt::ShiftModifier);
    QApplication::processEvents();
    CHECK_EQ(t->round(), 1);
    // Esc closes the card
    QPointer<KeyTrainer> card = t;
    QTest::keyClick(t, Qt::Key_Escape);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QApplication::processEvents();
    CHECK(!card);
    b.applyPreset("standard");
}

// Every button's text fits into the button (font metrics against its width), every label is wide enough for one
// word at least
void checkFits(QWidget* root, const QString& where)
{
    for (QPushButton* p : root->findChildren<QPushButton*>()) {
        if (!p->isVisible() || p->text().isEmpty()) continue;
        const int need = p->fontMetrics().horizontalAdvance(QString(p->text()).remove('&')) + 8;
        Check::report(need <= p->width(), "button text cut", __FILE__, __LINE__,
                      QString("%1: \"%2\" needs %3 px, has %4").arg(where, p->text()).arg(need).arg(p->width()));
    }
    for (QLabel* l : root->findChildren<QLabel*>()) {
        if (!l->isVisible() || l->text().isEmpty() || l->wordWrap()) continue;
        const int need = l->fontMetrics().horizontalAdvance(l->text());
        Check::report(need <= l->contentsRect().width() + 1, "label text cut", __FILE__, __LINE__,
                      QString("%1: \"%2\" needs %3 px, has %4").arg(where, l->text()).arg(need).arg(l->width()));
    }
    for (QComboBox* c : root->findChildren<QComboBox*>()) {
        if (!c->isVisible()) continue;
        const int need = c->fontMetrics().horizontalAdvance(c->currentText()) + 30;
        Check::report(need <= c->width(), "combo text cut", __FILE__, __LINE__,
                      QString("%1: \"%2\" needs %3 px, has %4").arg(where, c->currentText()).arg(need).arg(c->width()));
    }
}

void testLanguages(Engine& engine)
{
    const QFont normal = QApplication::font();
    QFont big = normal;
    big.setPointSizeF(normal.pointSizeF() * 1.25);
    QApplication::setFont(big);
    for (const char* lang : {"en", "ru"}) {
        I18n::install(lang);
        auto w = std::make_unique<MainWindow>(&engine);
        w->disableAutosave();
        w->resize(1600, 950);
        w->show();
        QApplication::processEvents();
        InputBindings::instance().applyPreset("premiere");

        {
            KeyBindingsDialog dlg(w.get());
            dlg.show();
            QApplication::processEvents();
            dlg.importFile(fixture()); // the summary line shows
            QApplication::processEvents();
            checkFits(&dlg, QString("dialog %1").arg(lang));
            if (!dumpDir().isEmpty()) dlg.grab().save(dumpDir() + QString("/keys-dialog-%1.png").arg(lang));
        }

        auto* t = new KeyTrainer(w.get(), 7);
        t->show();
        QApplication::processEvents();
        press(t, "F7"); // the "that was F7" line
        QApplication::processEvents();
        checkFits(t, QString("trainer %1").arg(lang));
        if (!dumpDir().isEmpty()) t->grab().save(dumpDir() + QString("/trainer-%1.png").arg(lang));
        while (!t->finished()) t->skip();
        QApplication::processEvents();
        checkFits(t, QString("trainer end %1").arg(lang));
        if (!dumpDir().isEmpty()) t->grab().save(dumpDir() + QString("/trainer-end-%1.png").arg(lang));
        t->close();
        InputBindings::instance().applyPreset("standard");
        w->close();
        w.reset();
        QApplication::processEvents();
    }
    QApplication::setFont(normal);
    I18n::install("de");
}

} // namespace

// The mouse wheel in the key bindings dialog: one action per modifier, quick sets like other editors (the keys stay),
// takes effect at once and lands in keybindings.json; a whole key preset brings its own wheel again
void testWheelBindings()
{
    InputBindings& b = InputBindings::instance();
    b.applyPreset("standard");
    const QString split = in("split").value(0);
    KeyBindingsDialog dlg;
    dlg.show();
    auto* preset = dlg.findChild<QComboBox*>("wheel_preset");
    auto* plain = dlg.findChild<QComboBox*>("wheel_none");
    auto* ctrl = dlg.findChild<QComboBox*>("wheel_ctrl");
    if (!CHECK(preset && plain && ctrl && dlg.findChild<QComboBox*>("wheel_shift") && dlg.findChild<QComboBox*>("wheel_alt")))
        return;
    // Standard: what schneidi did before (wheel up/down, Ctrl sideways, Alt zoom, Shift track height)
    CHECK_EQ(preset->currentData().toString(), QString("standard"));
    CHECK(WheelAction(plain->currentData().toInt()) == WheelAction::ScrollVertical);
    CHECK(WheelAction(ctrl->currentData().toInt()) == WheelAction::ScrollHorizontal);
    CHECK(b.wheelAction(Qt::AltModifier) == WheelAction::Zoom);
    // Quick set Vegas: the wheel zooms at once, saved, the rows show it, the keys stay
    preset->setCurrentIndex(preset->findData("vegas"));
    emit preset->activated(preset->currentIndex());
    CHECK(b.wheelAction(Qt::NoModifier) == WheelAction::Zoom);
    CHECK(b.wheelAction(Qt::ShiftModifier) == WheelAction::ScrollVertical);
    CHECK(WheelAction(plain->currentData().toInt()) == WheelAction::Zoom);
    CHECK_EQ(in("split").value(0), split);
    const auto stored = [&](const char* mod) {
        QFile f(b.filePath());
        f.open(QIODevice::ReadOnly);
        return QJsonDocument::fromJson(f.readAll()).object().value("wheel").toObject().value(mod).toString();
    };
    CHECK_EQ(stored("none"), QString("zoom"));
    // Each quick set is distinct and the dialog finds it again
    for (const QString& id : InputBindings::wheelPresetIds()) {
        b.applyWheelPreset(id);
        CHECK_EQ(b.currentWheelPreset(), id);
    }
    CHECK(b.wheelAction(Qt::ControlModifier) == WheelAction::Zoom); // capcut
    // One row by hand: Ctrl+wheel = nothing -> "own"
    ctrl->setCurrentIndex(ctrl->findData(int(WheelAction::None)));
    emit ctrl->activated(ctrl->currentIndex());
    CHECK(b.wheelAction(Qt::ControlModifier) == WheelAction::None);
    CHECK_EQ(stored("ctrl"), QString("none"));
    CHECK(b.currentWheelPreset().isEmpty());
    CHECK(preset->currentData().toString().isEmpty());
    // A whole key preset brings its wheel back
    b.applyPreset("standard");
    CHECK_EQ(b.currentWheelPreset(), QString("standard"));
}

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("key_presets");
    I18n::install("de");
    Theme::apply(app);
    InputBindings::instance().load();
    testReadKys();

    Check::initEngine();
    Engine engine;
    QString err;
    if (!CHECK(engine.init(&err))) return Check::result();
    std::setlocale(LC_NUMERIC, "C");
    {
        MainWindow w(&engine);
        w.disableAutosave();
        w.resize(1600, 950);
        w.show();
        w.activateWindow();
        QApplication::processEvents();
        testPresets();
        testWheelBindings();
        testImport();
        testKysContexts();
        testDuplicates();
        testLayoutNeutralKeys();
        testGroupKeysMigrated();
        testCaptureLayouts();
        testCaptureEscape();
        testPresetPreviewKeepsActions();
        testEscapeModesWin(w);
        testFieldUndo(w);
        testTrainer(w);
    }
    testLanguages(engine);
    return Check::result();
}
