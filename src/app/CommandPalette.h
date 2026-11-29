// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// The command search (Help › Search Command…, Ctrl+K; app/MainWindowCommands.cpp): a field over the top of the
// window and the best matches of the command index (core/CommandIndex.h) below it - name, the state of a switch (a
// tick), the value of a setting, the menu or settings page and the key. Up/Down/Page keys move, Enter (or a click)
// chooses, Esc or a click elsewhere closes it. What a choice does is the window's (`chosen`): it closes first, so
// the command acts on the window as from the menu.

#include "core/CommandIndex.h"

#include <QFrame>

class QLabel;
class QLineEdit;
class QListView;
class QStandardItemModel;

class CommandPalette : public QFrame {
    Q_OBJECT
public:
    explicit CommandPalette(QWidget* window);

    // What can be found; replaces the list before (the query and the shown results stay, refreshed)
    void setEntries(const QVector<CommandIndex::Entry>& entries);
    // Shown while the query is empty (the ones chosen last, newest first)
    void setRecent(const QStringList& ids) { m_recent = ids; }
    void popup(); // over the window's top, empty query, the field focused
    void dismiss();

    QLineEdit* field() const { return m_field; }
    QListView* list() const { return m_list; }
    QStringList shownIds() const; // the results as shown, in order (tests)
    QString currentId() const;
    static constexpr int kMaxResults = 30;

signals:
    void chosen(const QString& id);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void refresh();
    void choose();
    void place();
    void step(int rows);

    QLineEdit* m_field = nullptr;
    QListView* m_list = nullptr;
    QLabel* m_hint = nullptr;
    QStandardItemModel* m_model = nullptr;
    QVector<CommandIndex::Entry> m_entries;
    QStringList m_recent;
};
