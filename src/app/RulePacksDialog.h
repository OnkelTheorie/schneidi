// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "core/RulePacks.h"

#include <QDialog>

#include <optional>

class QLabel;
class QListWidget;
class QListWidgetItem;
class QPlainTextEdit;
class QPushButton;

// "Rule packs" for AIs (core/RulePacks.h; from Rules and Notes): schneidi's own and the installed ones to switch on and
// off, read, import, export and remove. Switching holds at once. A file is shown in full first, with characters nobody
// would see made visible, and installed only with "Take over" - switched off, like every pack.
class RulePacksDialog : public QDialog {
    Q_OBJECT
public:
    explicit RulePacksDialog(QWidget* parent = nullptr);

    bool preview(const QString& path); // a file to look at before it is taken over (without the file dialog: tests)

private:
    void fill(const QString& select = {});
    void showCurrent();
    void toggled(QListWidgetItem* item);
    void takeOver();
    void endPreview();
    void removeCurrent();
    void exportCurrent();
    void say(const QString& text);
    std::optional<RulePacks::Pack> current() const;

    QVector<RulePacks::Pack> m_packs;
    std::optional<RulePacks::Pack> m_new; // read from a file, not taken over yet
    QListWidget* m_list;
    QLabel* m_title;
    QLabel* m_about;
    QLabel* m_hidden;
    QPlainTextEdit* m_text;
    QPushButton* m_take;
    QPushButton* m_drop;
    QPushButton* m_import;
    QPushButton* m_export;
    QPushButton* m_remove;
    QLabel* m_used;
    QLabel* m_message;
};
