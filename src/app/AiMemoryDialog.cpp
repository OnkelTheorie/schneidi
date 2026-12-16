// SPDX-License-Identifier: AGPL-3.0-only
#include "app/AiMemoryDialog.h"

#include "app/Theme.h"
#include "core/I18n.h"

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QFile>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QLocale>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QShortcut>
#include <QTabWidget>
#include <QTextCursor>
#include <QVBoxLayout>

namespace {

QLabel* heading(const QString& text)
{
    auto* l = new QLabel(text);
    QFont f = l->font();
    f.setBold(true);
    l->setFont(f);
    return l;
}

QLabel* wrapped(const QString& text)
{
    auto* l = new QLabel(text);
    l->setWordWrap(true);
    return l;
}

} // namespace

QString AiMemoryDialog::Page::text() const { return edit ? edit->toPlainText().trimmed() : QString(); }

bool AiMemoryDialog::Page::tooLong() const { return text().size() > AiMemory::kMaxRules && text() != opened; }

AiMemoryDialog::Page AiMemoryDialog::makePage(const QString& title, const QString& hint, const QString& rules, const QString& name)
{
    Page p;
    p.opened = rules.trimmed();
    auto* page = new QWidget;
    auto* layout = new QVBoxLayout(page);
    layout->addWidget(wrapped(hint));
    p.edit = new QPlainTextEdit(p.opened);
    p.edit->setObjectName(name);
    p.edit->setPlaceholderText(T("Zum Beispiel:\n- Untertitel immer gelb, höchstens 4 Wörter\n- Keine Zooms auf Gesichter\n"
                                 "- Musik leiser als die Stimme"));
    p.edit->setTabChangesFocus(true);
    p.edit->setMinimumSize(300, 120);
    layout->addWidget(p.edit, 1);
    auto* row = new QHBoxLayout;
    auto* load = new QPushButton(T("Aus Datei laden…"));
    load->setAutoDefault(false);
    connect(load, &QPushButton::clicked, this, [this] {
        const QString path = QFileDialog::getOpenFileName(this, T("Regeln aus Datei laden"), {},
                                                          T("Textdateien") + " (*.md *.txt)");
        if (!path.isEmpty()) loadRules(path);
    });
    p.count = new QLabel;
    p.count->setObjectName(name + "_count");
    row->addWidget(load);
    row->addStretch(1);
    row->addWidget(p.count);
    layout->addLayout(row);
    connect(p.edit, &QPlainTextEdit::textChanged, this, &AiMemoryDialog::updateState);
    m_tabs->addTab(page, title);
    return p;
}

bool AiMemoryDialog::projectShown() const { return m_project.edit && m_tabs->currentIndex() == 1; }

// Rules that came with the project and are not accepted: adding to them would accept them unread (changed here = the
// user's own), so the suggestion goes to the general rules until then
bool AiMemoryDialog::takeIntoProject() const { return projectShown() && (!m_accept || m_accept->isChecked()); }

QWidget* AiMemoryDialog::makeSuggestion()
{
    auto* box = new QWidget;
    box->setObjectName("ai_suggestion");
    auto* layout = new QVBoxLayout(box);
    layout->setContentsMargins(0, 0, 0, 8);
    layout->addWidget(heading(T("Vorschlag einer KI")));
    layout->addWidget(wrapped(T("Gilt erst, wenn du ihn zu deinen Regeln hinzufügst. Dort kannst du ihn noch ändern.")));
    auto* text = new QPlainTextEdit(m_suggested);
    text->setObjectName("ai_suggestion_text");
    text->setReadOnly(true);
    text->setTabChangesFocus(true);
    text->setMinimumSize(300, 110);
    layout->addWidget(text, 1);
    auto* row = new QHBoxLayout;
    m_take = new QPushButton;
    m_take->setObjectName("ai_suggestion_take");
    m_take->setAutoDefault(false);
    connect(m_take, &QPushButton::clicked, this, &AiMemoryDialog::takeSuggestion);
    auto* discard = new QPushButton(T("Verwerfen"));
    discard->setObjectName("ai_suggestion_discard");
    discard->setAutoDefault(false);
    connect(discard, &QPushButton::clicked, this, [this] {
        m_suggestion = Suggestion::Discarded;
        m_suggestBox->hide();
    });
    row->addWidget(m_take);
    row->addWidget(discard);
    row->addStretch(1);
    layout->addLayout(row);
    return box;
}

void AiMemoryDialog::takeSuggestion()
{
    const bool project = takeIntoProject();
    QPlainTextEdit* edit = (project ? m_project : m_general).edit;
    m_tabs->setCurrentIndex(project ? 1 : 0);
    m_beforeTaking = edit->toPlainText();
    // Not setPlainText: Ctrl+Z takes it out again (updateState offers it anew)
    QTextCursor end(edit->document());
    end.movePosition(QTextCursor::End);
    end.insertText((edit->toPlainText().trimmed().isEmpty() ? QString() : QString("\n\n")) + m_suggested);
    edit->setTextCursor(end);
    m_takenInto = edit;
    m_suggestion = Suggestion::Taken;
    m_suggestBox->hide();
    edit->setFocus();
}

QString AiMemoryDialog::projectRules() const { return m_project.text(); }

AiMemoryDialog::AiMemoryDialog(const std::optional<QString>& projectRules, QWidget* parent)
    : QDialog(parent), m_opened(AiMemory::notes()), m_suggested(AiMemory::suggestedRules())
{
    setWindowTitle(T("Regeln und Notizen für die KI"));
    auto* layout = new QVBoxLayout(this);

    if (!m_suggested.isEmpty()) {
        m_suggestBox = makeSuggestion();
        layout->addWidget(m_suggestBox, 2);
    }
    layout->addWidget(heading(T("Deine Regeln")));
    m_tabs = new QTabWidget;
    m_tabs->setObjectName("ai_rules_tabs");
    layout->addWidget(m_tabs, 3);
    m_general = makePage(T("Alle Projekte"), T("Daran hält sich jede KI, in allen Projekten. Sie ändert hier nie etwas."),
                         AiMemory::rulesText(), "ai_rules");
    if (projectRules) {
        m_project = makePage(T("Nur dieses Projekt"), T("Gehen vor die allgemeinen Regeln. Sie liegen in der Projektdatei: "
                                                        "Wer das Projekt bekommt, kann sie lesen."),
                             *projectRules, "ai_project_rules");
        if (!AiMemory::projectRulesTrusted(m_project.opened)) {
            m_accept = new QCheckBox(T("Diese Regeln kamen mit dem Projekt. Sie sollen gelten"));
            m_accept->setObjectName("ai_project_accept");
            m_tabs->widget(1)->layout()->addWidget(m_accept);
            m_tabs->setCurrentIndex(1); // to be read first
            // Rewritten here they are the user's own: the tick shows that they will hold
            connect(m_project.edit, &QPlainTextEdit::textChanged, this, 
                    [this] { m_accept->setChecked(m_project.text() != m_project.opened); });
        }
    }

    layout->addSpacing(8);
    layout->addWidget(heading(T("Notizen der KI")));
    m_enabled = new QCheckBox(T("Die KI darf sich merken, was ich ihr sage"));
    m_enabled->setObjectName("ai_notes_enabled");
    m_enabled->setChecked(m_opened.enabled);
    layout->addWidget(m_enabled);
    m_empty = wrapped(T("Noch nichts gemerkt. Sag der KI zum Beispiel: „Merk dir: keine Musik unter Interviews.“"));
    layout->addWidget(m_empty);
    m_notes = new QListWidget;
    m_notes->setObjectName("ai_notes");
    m_notes->setWordWrap(true);
    m_notes->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_notes->setMinimumHeight(90);
    for (const AiMemory::Note& n : m_opened.list) {
        auto* item = new QListWidgetItem(n.text, m_notes);
        item->setData(Qt::UserRole, n.id);
        item->setFlags(item->flags() | Qt::ItemIsEditable);
        item->setToolTip(T("Gemerkt am %1. Doppelklick zum Ändern.").arg(QLocale().toString(n.date, QLocale::ShortFormat)));
    }
    layout->addWidget(m_notes, 2);
    m_delete = new QPushButton(T("Löschen"));
    m_delete->setObjectName("ai_notes_delete");
    m_delete->setAutoDefault(false);
    const auto removeSelected = [this] {
        qDeleteAll(m_notes->selectedItems());
        updateState();
    };
    connect(m_delete, &QPushButton::clicked, this, removeSelected);
    auto* del = new QShortcut(QKeySequence::Delete, m_notes, nullptr, nullptr, Qt::WidgetShortcut);
    connect(del, &QShortcut::activated, this, removeSelected);
    layout->addWidget(m_delete, 0, Qt::AlignLeft);

    layout->addSpacing(8);
    layout->addWidget(wrapped(T("Allgemeine Regeln und Notizen liegen nur auf diesem Gerät. Arbeitest du mit einer KI, geht der Text mit jeder "
                                "Anfrage an ihren Anbieter.")));
    m_message = wrapped({});
    m_message->setObjectName("ai_memory_message");
    m_message->setStyleSheet(QString("color: %1").arg(Theme::warning.name()));
    m_message->hide();
    layout->addWidget(m_message);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    m_ok = buttons->button(QDialogButtonBox::Ok);
    m_ok->setObjectName("ai_memory_ok");
    buttons->button(QDialogButtonBox::Cancel)->setText(T("Abbrechen"));
    connect(buttons, &QDialogButtonBox::accepted, this, &AiMemoryDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);

    connect(m_enabled, &QCheckBox::toggled, this, &AiMemoryDialog::updateState);
    if (m_accept) connect(m_accept, &QCheckBox::toggled, this, &AiMemoryDialog::updateState);
    connect(m_tabs, &QTabWidget::currentChanged, this, &AiMemoryDialog::updateState);
    connect(m_notes, &QListWidget::itemSelectionChanged, this, &AiMemoryDialog::updateState);
    updateState();
    resize(520, m_suggestBox ? 740 : 560);
}

void AiMemoryDialog::updateState()
{
    if (!m_ok) return; // (still being built)
    for (const Page* p : {&m_general, &m_project}) {
        if (!p->edit) continue;
        const qsizetype n = p->text().size();
        p->count->setText(T("%1 von %2 Zeichen").arg(n).arg(AiMemory::kMaxRules));
        p->count->setStyleSheet(n > AiMemory::kMaxRules ? QString("color: %1").arg(Theme::warning.name()) : QString());
    }
    if (m_suggestion == Suggestion::Taken && m_takenInto->toPlainText() == m_beforeTaking) {
        m_suggestion = Suggestion::None;
        m_suggestBox->show();
    }
    if (m_take) m_take->setText(takeIntoProject() ? T("Zu den Regeln dieses Projekts hinzufügen") : T("Zu den Regeln für alle Projekte hinzufügen"));
    // A text that was too long already may stay so (its start counts) while something else is changed
    m_ok->setEnabled(!m_general.tooLong() && !m_project.tooLong());
    const bool any = m_notes->count() > 0;
    m_empty->setVisible(!any);
    m_notes->setVisible(any);
    m_delete->setVisible(any);
    m_notes->setEnabled(m_enabled->isChecked());
    m_delete->setEnabled(m_enabled->isChecked() && !m_notes->selectedItems().isEmpty());
}

bool AiMemoryDialog::loadRules(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        m_message->setText(T("Datei nicht lesbar: %1").arg(path));
        m_message->show();
        return false;
    }
    // More than fits is loaded too (the counter says so, OK waits): the user decides what to shorten
    QString text = QString::fromUtf8(f.read(AiMemory::kMaxFile));
    if (text.startsWith(QChar(0xfeff))) text.remove(0, 1);
    m_message->hide();
    (projectShown() ? m_project : m_general).edit->setPlainText(text.trimmed()); // Ctrl+Z is gone after setPlainText, Cancel keeps the old rules
    return true;
}

void AiMemoryDialog::accept()
{
    const auto openedText = [this](int id) {
        for (const AiMemory::Note& n : m_opened.list)
            if (n.id == id) return n.text;
        return QString();
    };
    QString err;
    const auto failed = [&] {
        m_message->setText(T("Nicht gespeichert: %1").arg(err));
        m_message->show();
    };
    // Everything that can be refused first: a half saved dialog could not be cancelled any more
    for (int i = 0; i < m_notes->count(); ++i)
        if (const qsizetype n = m_notes->item(i)->text().simplified().size(); n > AiMemory::kMaxNote && m_notes->item(i)->text().simplified() != openedText(m_notes->item(i)->data(Qt::UserRole).toInt())) {
            m_notes->setCurrentRow(i);
            m_message->setText(T("Diese Notiz ist zu lang: %1 von höchstens %2 Zeichen").arg(n).arg(AiMemory::kMaxNote));
            m_message->show();
            return;
        }
    if (m_general.tooLong() || m_project.tooLong()) return; // (OK is off then)
    if (const QString rules = m_general.text(); rules != m_general.opened) {
        if (!AiMemory::setRules(rules, &err)) return failed();
        m_general.opened = rules;
        m_changed = true;
    }
    if (m_enabled->isChecked() != m_opened.enabled) {
        if (!AiMemory::setNotesEnabled(m_enabled->isChecked(), &err)) return failed();
        m_opened.enabled = m_enabled->isChecked();
        m_changed = true;
    }
    for (AiMemory::Note& n : m_opened.list) {
        QString text, code;
        for (int i = 0; i < m_notes->count(); ++i)
            if (m_notes->item(i)->data(Qt::UserRole).toInt() == n.id) text = m_notes->item(i)->text().simplified();
        if (text == n.text) continue;
        // Emptied = deleted; one an AI removed meanwhile (NOT_FOUND) is gone as well
        const bool ok = text.isEmpty() ? AiMemory::removeNote(n.id, &err, &code) : AiMemory::changeNote(n.id, text, &err, &code);
        if (!ok && code != QLatin1String("NOT_FOUND")) return failed();
        n.text = text;
        m_changed = true;
    }
    // (a suggestion replaced by a newer one meanwhile: that one waits for the next time)
    if (m_suggestion != Suggestion::None && !AiMemory::dropSuggestion(m_suggested, &err)) return failed();
    // The project's rules written or accepted here hold from now on; foreign ones left alone do not. Last: nothing can
    // fail (and be cancelled) after it
    if (!m_accept || m_accept->isChecked())
        if (!AiMemory::trustProjectRules(m_project.text(), &err)) return failed();
    QDialog::accept();
}
