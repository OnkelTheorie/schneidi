// SPDX-License-Identifier: AGPL-3.0-only
#include "app/SettingsIndex.h"

#include "app/SettingsDialog.h"
#include "core/I18n.h"

#include <QAbstractSpinBox>
#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHash>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QSpinBox>
#include <QTabWidget>

namespace SettingsIndex {

using CommandIndex::Entry;
using CommandIndex::Kind;

QStringList alt(const QString& shown) { return I18n::otherNames(shown); }

QString english(const QString& shown)
{
    const QString e = I18n::englishOf(shown);
    return e.isEmpty() ? shown : e;
}

namespace {

bool contains(QLayout* layout, const QWidget* w)
{
    for (int i = 0; i < layout->count(); ++i) {
        QLayoutItem* it = layout->itemAt(i);
        if (it->widget() && (it->widget() == w || it->widget()->isAncestorOf(w))) return true;
        if (it->layout() && contains(it->layout(), w)) return true;
    }
    return false;
}

// The label of the form row a field is in (also inside a row's own layout: count + unit), empty = none
QString rowLabel(const SettingsDialog& dlg, const QWidget* w)
{
    for (QFormLayout* form : dlg.findChildren<QFormLayout*>()) {
        for (int row = 0; row < form->rowCount(); ++row) {
            QLayoutItem* field = form->itemAt(row, QFormLayout::FieldRole);
            if (!field) field = form->itemAt(row, QFormLayout::SpanningRole);
            if (!field) continue;
            const bool here = (field->widget() && (field->widget() == w || field->widget()->isAncestorOf(w)))
                              || (field->layout() && contains(field->layout(), w));
            if (!here) continue;
            QLayoutItem* label = form->itemAt(row, QFormLayout::LabelRole);
            if (auto* l = label ? qobject_cast<QLabel*>(label->widget()) : nullptr) return l->text();
            return {};
        }
    }
    return {};
}

QString groupTitle(const QWidget* w)
{
    for (const QWidget* p = w->parentWidget(); p; p = p->parentWidget())
        if (auto* box = qobject_cast<const QGroupBox*>(p)) return box->title();
    return {};
}

bool isField(const QWidget* w)
{
    return qobject_cast<const QCheckBox*>(w) || qobject_cast<const QComboBox*>(w)
           || qobject_cast<const QAbstractSpinBox*>(w) || qobject_cast<const QLineEdit*>(w)
           || qobject_cast<const QPlainTextEdit*>(w);
}

QString pageName(const SettingsDialog& dlg, int tab) { return dlg.tabs()->tabText(tab).remove('&'); }

} // namespace

Entry entry(const SettingsDialog& dlg, QWidget* w)
{
    Entry e;
    e.id = w->objectName();
    e.field = e.id;
    const int tab = dlg.tabOf(w);
    e.page = SettingsDialog::tabId(tab);
    const QString label = rowLabel(dlg, w);
    const QString group = groupTitle(w);
    const QString page = pageName(dlg, tab);
    e.where = T("Einstellungen") + " › " + page + (group.isEmpty() || group == page ? QString() : " › " + group);
    e.whereAlt = alt(T("Einstellungen")) + alt(page) + alt(group);
    if (!group.isEmpty()) e.keywords << group;
    if (auto* box = qobject_cast<QCheckBox*>(w)) {
        e.kind = Kind::Toggle;
        e.name = label.isEmpty() ? box->text() : label + ": " + box->text();
        e.alt = alt(box->text());
        if (!label.isEmpty()) e.keywords << label << alt(label);
        e.value = box->isChecked() ? "on" : "off";
    } else if (auto* combo = qobject_cast<QComboBox*>(w)) {
        e.kind = Kind::Choice;
        e.name = label;
        e.alt = alt(label);
        QStringList used;
        // On/off boxes say on/off: "An" among the items' sources makes "Aus" off (the dictionary's English of "Aus"
        // is "None", like "Keine"'s: the source of a shown "None" is ambiguous, all of them count)
        bool hasOn = false;
        for (int i = 0; i < combo->count(); ++i) hasOn |= I18n::sourcesOf(combo->itemText(i)).contains("An");
        for (int i = 0; i < combo->count(); ++i) {
            CommandIndex::Choice c;
            c.name = combo->itemText(i);
            c.alt = alt(c.name);
            const QStringList sources = I18n::sourcesOf(c.name);
            c.value = sources.contains("An")                  ? QStringLiteral("on")
                      : hasOn && sources.contains("Aus")      ? QStringLiteral("off")
                                                              : CommandIndex::slug(english(c.name));
            if (c.value.isEmpty()) c.value = QString::number(i + 1);
            if (used.contains(c.value)) c.value += "_" + QString::number(i + 1);
            used << c.value;
            e.choices << c;
        }
        if (combo->currentIndex() >= 0) e.value = e.choices.value(combo->currentIndex()).value;
    } else if (auto* spin = qobject_cast<QSpinBox*>(w)) {
        e.kind = Kind::Number;
        e.name = label;
        e.alt = alt(label);
        e.value = QString::number(spin->value());
        e.min = spin->minimum();
        e.max = spin->maximum();
    } else if (auto* dspin = qobject_cast<QDoubleSpinBox*>(w)) {
        e.kind = Kind::Number;
        e.name = label;
        e.alt = alt(label);
        e.value = QString::number(dspin->value());
        e.min = dspin->minimum();
        e.max = dspin->maximum();
    } else {
        e.kind = Kind::Text;
        e.name = label;
        e.alt = alt(label);
    }
    if (e.name.isEmpty()) e.name = group; // a field without a label of its own
    e.enabled = w->isEnabledTo(const_cast<SettingsDialog*>(&dlg));
    return e;
}

QVector<Field> fields(const SettingsDialog& dlg)
{
    QVector<Field> out;
    QTabWidget* tabs = dlg.tabs();
    for (int t = 0; t < tabs->count(); ++t) {
        Entry page;
        page.id = "settings_page_" + SettingsDialog::tabId(t);
        page.kind = Kind::Page;
        page.page = SettingsDialog::tabId(t);
        const QString name = pageName(dlg, t);
        page.name = T("Einstellungen") + " › " + name;
        page.alt = alt(T("Einstellungen")) + alt(name);
        page.where = T("Einstellungen");
        out.append({page, nullptr});
    }
    QHash<QString, int> seen;
    for (QWidget* w : dlg.findChildren<QWidget*>()) {
        const QString id = w->objectName();
        if (id.isEmpty() || id.startsWith("qt_") || !isField(w) || seen.contains(id)) continue;
        // (the line edit inside a spin box or box has no name of its own; hidden fields: not on this computer)
        const int tab = dlg.tabOf(w);
        if (tab < 0) continue;
        bool hidden = false; // (by its page: hidden on this computer; the tab widget hides the pages not shown)
        for (const QWidget* p = w; p && p != dlg.tabs()->widget(tab); p = p->parentWidget()) hidden |= p->isHidden();
        if (hidden) continue;
        Entry e = entry(dlg, w);
        if (e.name.isEmpty()) continue;
        seen.insert(id, out.size());
        out.append({e, w});
    }
    return out;
}

bool setValue(QWidget* w, const Entry& e, const QString& value)
{
    if (auto* box = qobject_cast<QCheckBox*>(w)) {
        box->setChecked(value == QLatin1String("on"));
        return true;
    }
    if (auto* spin = qobject_cast<QSpinBox*>(w)) {
        spin->setValue(qRound(value.toDouble()));
        return true;
    }
    if (auto* dspin = qobject_cast<QDoubleSpinBox*>(w)) {
        dspin->setValue(value.toDouble());
        return true;
    }
    if (auto* combo = qobject_cast<QComboBox*>(w)) {
        const int i = CommandIndex::choiceIndex(e, value);
        if (i < 0 || i >= combo->count()) return false;
        combo->setCurrentIndex(i);
        return true;
    }
    return false;
}

} // namespace SettingsIndex
