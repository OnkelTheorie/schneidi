// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "core/AiMemory.h"

#include <QDialog>

class QCheckBox;
class QLabel;
class QListWidget;
class QPlainTextEdit;
class QPushButton;

// "Rules and Notes" for AIs (core/AiMemory.h; AI panel › ⋯ and Workspace): the user's own rules as text (typed or
// taken from a .md/.txt file) and the notes the AIs kept, each to change (double click) or delete, or switched off.
// OK writes only what was changed here, so a note an AI keeps meanwhile stays.
class AiMemoryDialog : public QDialog {
    Q_OBJECT
public:
    explicit AiMemoryDialog(QWidget* parent = nullptr);

    bool changed() const { return m_changed; } // after OK: something is different now
    bool loadRules(const QString& path);       // a file's text into the rules (without the file dialog: tests)

    void accept() override;

private:
    void updateState();

    AiMemory::Notes m_opened;
    QString m_openedRules;
    bool m_changed = false;
    QPlainTextEdit* m_rules;
    QLabel* m_count;
    QCheckBox* m_enabled;
    QListWidget* m_notes;
    QLabel* m_empty;
    QPushButton* m_delete;
    QPushButton* m_ok;
    QLabel* m_message;
};
