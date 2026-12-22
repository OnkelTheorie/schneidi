// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "core/AiMemory.h"

#include <QDialog>
#include <QSet>

#include <optional>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QListWidgetItem;
class QPlainTextEdit;
class QPushButton;
class QTabWidget;

// "Rules and Notes" for AIs (core/AiMemory.h; AI panel › ⋯ and Workspace): the user's own rules as text (typed or
// taken from a .md/.txt file), for all projects and for the open one, and the notes the AIs kept, each to change (double click) or delete, or switched off.
// Rules an AI suggested come first: added to the shown rules or discarded, like everything here only with OK.
// OK writes only what was changed here, so a note an AI keeps meanwhile stays.
class AiMemoryDialog : public QDialog {
    Q_OBJECT
public:
    // projectRules: those of the open project (Project::aiRules); without: no tab for them
    explicit AiMemoryDialog(const std::optional<QString>& projectRules = {}, QWidget* parent = nullptr);

    bool changed() const { return m_changed; } // after OK: the general rules or the notes are different now
    QString projectRules() const;              // as edited; the caller puts them into the project (an undo step)
    bool loadRules(const QString& path);       // a file's text into the shown rules (without the file dialog: tests)

    // What OK did with the suggestion of an AI (None: there was none, or it still waits)
    enum class Suggestion { None, Taken, Discarded };
    Suggestion suggestion() const { return m_suggestion; }

    void accept() override;

private:
    void populateNotes();
    void updateState();
    void updateNoteEditor();
    void applyNoteMeta();
    void clearPreferences();
    void refreshItemToolTip(QListWidgetItem* item) const;
    QWidget* makeSuggestion();
    void takeSuggestion();
    bool projectShown() const;
    bool takeIntoProject() const;

    // The rules of one tab
    struct Page {
        QPlainTextEdit* edit = nullptr;
        QLabel* count = nullptr;
        QString opened;
        QString text() const;
        bool tooLong() const; // and changed here: one that was too long already may stay
    };
    Page makePage(const QString& title, const QString& hint, const QString& rules, const QString& name);

    AiMemory::Notes m_opened;
    QSet<int> m_clearedPrefIds; // ids removed via "Delete preferences…" (deleted only if still a preference on disk)
    bool m_changed = false;
    QString m_suggested; // as it was when the dialog opened
    Suggestion m_suggestion = Suggestion::None;
    bool m_suggestionDropped = false;
    QPlainTextEdit* m_takenInto = nullptr; // and what stood there before it
    QString m_beforeTaking;
    QWidget* m_suggestBox = nullptr;
    QPushButton* m_take = nullptr;
    QTabWidget* m_tabs;
    Page m_general, m_project;
    QCheckBox* m_accept = nullptr; // rules that came with the project: hold only with this
    QCheckBox* m_enabled;
    QListWidget* m_notes;
    QWidget* m_noteEditor = nullptr;
    QComboBox* m_noteKind = nullptr;
    QLineEdit* m_noteScope = nullptr;
    QLabel* m_empty;
    QLabel* m_resting = nullptr;
    QPushButton* m_delete;
    QPushButton* m_clearPrefs = nullptr;
    QPushButton* m_ok = nullptr;
    QLabel* m_message;
};
