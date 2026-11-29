// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// The app settings as entries of the command index (core/CommandIndex.h): read from a SettingsDialog, so every field
// the dialog has is found without a second list to keep up to date. A field counts when it has an object name and is
// shown: check box = Toggle, box = Choice, spin box = Number, text = Text; its name is its row's label (a check box
// beside a label: "Label: text"), its place the page and group. Plus one entry per page. Values for the AI are ids
// made from the English texts ("on"/"off", "whole_timeline"), the same in every UI language.

#include "core/CommandIndex.h"

#include <QVector>

class QWidget;
class SettingsDialog;

namespace SettingsIndex {

struct Field {
    CommandIndex::Entry entry;
    QWidget* widget = nullptr;
};

// Every field of the dialog (in page order) and the pages ("settings_page_<id>", widget = nullptr)
QVector<Field> fields(const SettingsDialog& dlg);
// The entry of one field as it is now (its value), for a widget of fields()
CommandIndex::Entry entry(const SettingsDialog& dlg, QWidget* widget);
// Puts a value into a field (Toggle "on"/"off", Choice: a choice's index). false = not this kind of field
bool setValue(QWidget* widget, const CommandIndex::Entry& entry, const QString& value);
// Other names of a shown text (I18n::otherNames) plus the shown text's English, as the index wants them
QStringList alt(const QString& shown);
QString english(const QString& shown); // the English of a shown text (the shown text if there is none)

} // namespace SettingsIndex
