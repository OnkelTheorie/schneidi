// SPDX-License-Identifier: AGPL-3.0-only
#include "app/AiMemoryDialog.h"

#include "app/RulePacksDialog.h"
#include "app/Theme.h"
#include "core/I18n.h"
#include "ui/touch/Touch.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFile>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLocale>
#include <QMessageBox>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QShortcut>
#include <QSignalBlocker>
#include <QStyledItemDelegate>
#include <QTabBar>
#include <QTabWidget>
#include <QTextCursor>
#include <QVBoxLayout>

namespace {

constexpr int kRoleId = Qt::UserRole;
constexpr int kRoleKind = Qt::UserRole + 1;
constexpr int kRoleScope = Qt::UserRole + 2;
constexpr int kRoleDate = Qt::UserRole + 3;
constexpr int kRoleRawKind = Qt::UserRole + 4;
constexpr int kRoleSavedScope = Qt::UserRole + 5;

bool isLearnedPreference(AiMemory::Kind kind)
{
    return kind == AiMemory::Kind::Likes || kind == AiMemory::Kind::Avoid;
}

QString kindLabel(AiMemory::Kind kind, const QString& rawKind = {})
{
    switch (kind) {
    case AiMemory::Kind::Likes: return T("Mag ich");
    case AiMemory::Kind::Avoid: return T("Vermeiden");
    case AiMemory::Kind::Unknown: return rawKind.isEmpty() ? QStringLiteral("unknown") : rawKind;
    case AiMemory::Kind::Note: break;
    }
    return T("Notiz");
}

// Draws each note with its optional kind badge and scope line above the wrapped text, while keeping Qt::DisplayRole
// and Qt::EditRole as the pure note text (so double-click edits only the text).
class NoteItemDelegate : public QStyledItemDelegate {
public:
    explicit NoteItemDelegate(QListWidget* list) : QStyledItemDelegate(list), m_list(list) {}

    void paint(QPainter* p, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        QStyleOptionViewItem opt(option);
        initStyleOption(&opt, index);
        const auto kind = AiMemory::Kind(index.data(kRoleKind).toInt());
        const QString rawKind = index.data(kRoleRawKind).toString();
        const QString scope = index.data(kRoleScope).toString().simplified();
        const bool hasMeta = kind != AiMemory::Kind::Note || !scope.isEmpty();

        p->save();
        if (opt.state & QStyle::State_Selected)
            p->fillRect(opt.rect, opt.palette.highlight());
        else if (opt.backgroundBrush.style() != Qt::NoBrush)
            p->fillRect(opt.rect, opt.backgroundBrush);

        const bool selected = opt.state & QStyle::State_Selected;
        const bool enabled = opt.state & QStyle::State_Enabled;
        QRect area = opt.rect.adjusted(6, 4, -6, -4);
        if (hasMeta) {
            QFont metaFont = opt.font;
            metaFont.setPointSizeF(std::max(7.5, metaFont.pointSizeF() - 1.0));
            metaFont.setBold(true);
            const QFontMetrics fm(metaFont);
            const QString tag = kindLabel(kind, rawKind);
            const int pillW = std::min(area.width(), fm.horizontalAdvance(tag) + 10);
            const int pillH = fm.height() + 2;
            const QRect pill(area.left(), area.top(), pillW, pillH);
            const QColor accent = kind == AiMemory::Kind::Likes   ? Theme::meterLow
                                  : kind == AiMemory::Kind::Avoid ? Theme::warning
                                                                  : Theme::textDim;
            const QColor bg = selected ? Theme::mix(opt.palette.highlight().color(), accent, 0.35)
                                       : Theme::mix(Theme::panel, accent, 0.22);
            p->setRenderHint(QPainter::Antialiasing, true);
            p->setPen(Qt::NoPen);
            p->setBrush(enabled ? bg : Theme::control);
            p->drawRoundedRect(pill, 3, 3);
            p->setFont(metaFont);
            p->setPen(selected ? opt.palette.highlightedText().color() : (enabled ? accent : Theme::textFaint));
            p->drawText(pill, Qt::AlignCenter, fm.elidedText(tag, Qt::ElideRight, pillW - 4));

            if (!scope.isEmpty() && area.width() > pillW + 8) {
                metaFont.setBold(false);
                p->setFont(metaFont);
                const QFontMetrics sfm(metaFont);
                const QRect scopeRect(pill.right() + 6, area.top(), area.right() - (pill.right() + 6), pillH);
                p->setPen(selected ? opt.palette.highlightedText().color()
                                   : (enabled ? Theme::textDim : Theme::textFaint));
                p->drawText(scopeRect, Qt::AlignVCenter | Qt::AlignLeft,
                            sfm.elidedText(scope, Qt::ElideRight, scopeRect.width()));
            }
            area.setTop(area.top() + pillH + 3);
        }

        p->setFont(opt.font);
        p->setPen(selected ? opt.palette.highlightedText().color() : (enabled ? opt.palette.text().color() : Theme::textFaint));
        p->drawText(area, Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap, opt.text);
        p->restore();
    }

    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        QStyleOptionViewItem opt(option);
        initStyleOption(&opt, index);
        const int avail = std::max(120, (m_list && m_list->viewport() ? m_list->viewport()->width() : opt.rect.width()) - 12);
        const auto kind = AiMemory::Kind(index.data(kRoleKind).toInt());
        const QString scope = index.data(kRoleScope).toString().simplified();
        const bool hasMeta = kind != AiMemory::Kind::Note || !scope.isEmpty();

        int h = 8; // top + bottom padding
        if (hasMeta) {
            QFont metaFont = opt.font;
            metaFont.setPointSizeF(std::max(7.5, metaFont.pointSizeF() - 1.0));
            metaFont.setBold(true);
            h += QFontMetrics(metaFont).height() + 5;
        }
        const QRect textBounds = QFontMetrics(opt.font).boundingRect(QRect(0, 0, avail, 10000), Qt::AlignLeft | Qt::TextWordWrap, opt.text);
        h += std::max(QFontMetrics(opt.font).height(), textBounds.height());
        return {avail + 12, h};
    }

private:
    QListWidget* m_list = nullptr;
};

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
    p.edit->setMinimumSize(180, 90);
    // Ignore QPlainTextEdit's tall default sizeHint (192 px) so the notes list gets the vertical stretch
    p.edit->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Ignored);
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
    text->setMinimumSize(180, 90);
    layout->addWidget(text, 1);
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
    // Stacked with AlignLeft so the long take-button and discard both fit comfortably at 360 px width
    layout->addWidget(m_take, 0, Qt::AlignLeft);
    layout->addWidget(discard, 0, Qt::AlignLeft);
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
    layout->setContentsMargins(10, 10, 10, 10);

    if (!m_suggested.isEmpty()) {
        m_suggestBox = makeSuggestion();
        layout->addWidget(m_suggestBox, 2);
    }
    layout->addWidget(heading(T("Deine Regeln")));
    m_tabs = new QTabWidget;
    m_tabs->setObjectName("ai_rules_tabs");
    m_tabs->setUsesScrollButtons(true);
    m_tabs->tabBar()->setExpanding(false);
    layout->addWidget(m_tabs, 1);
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

    auto* packs = new QPushButton(T("Regelpakete…"));
    packs->setObjectName("ai_rule_packs");
    packs->setAutoDefault(false);
    packs->setToolTip(T("Fertige Regeln zum Anschalten, auch aus einer Datei. Schalten gilt sofort."));
    connect(packs, &QPushButton::clicked, this, [this] { RulePacksDialog(this).exec(); });
    layout->addWidget(packs, 0, Qt::AlignLeft);

    layout->addSpacing(8);
    layout->addWidget(heading(T("Notizen der KI")));
    m_enabled = new QCheckBox(T("Die KI darf sich merken, was ich ihr sage"));
    m_enabled->setObjectName("ai_notes_enabled");
    m_enabled->setChecked(m_opened.enabled);
    layout->addWidget(m_enabled);
    m_empty = wrapped(T("Noch nichts gemerkt. Sag der KI zum Beispiel: „Merk dir: keine Musik unter Interviews.“"));
    layout->addWidget(m_empty);
    m_resting = wrapped(T("Vorlieben ruhen: „KI an mich anpassen“ ist aus."));
    m_resting->setObjectName("ai_preferences_resting");
    m_resting->setStyleSheet(QString("color: %1").arg(Theme::textDim.name()));
    layout->addWidget(m_resting);
    m_notes = new QListWidget;
    m_notes->setObjectName("ai_notes");
    m_notes->setWordWrap(true);
    m_notes->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_notes->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_notes->setMinimumSize(180, 180);
    m_notes->setItemDelegate(new NoteItemDelegate(m_notes));
    populateNotes();
    layout->addWidget(m_notes, 3);

    // Editable kind and scope for the selected note (usable at 360 px width)
    m_noteEditor = new QWidget;
    auto* metaRow = new QHBoxLayout(m_noteEditor);
    metaRow->setContentsMargins(0, 0, 0, 0);
    metaRow->setSpacing(6);
    m_noteKind = new QComboBox;
    m_noteKind->setObjectName("ai_note_kind");
    m_noteKind->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_noteKind->setMinimumContentsLength(6);
    m_noteKind->addItem(T("Notiz"), int(AiMemory::Kind::Note));
    m_noteKind->addItem(T("Mag ich"), int(AiMemory::Kind::Likes));
    m_noteKind->addItem(T("Vermeiden"), int(AiMemory::Kind::Avoid));
    m_noteKind->setToolTip(T("Art der Notiz: normale Notiz oder gelernte Vorliebe"));
    m_noteScope = new QLineEdit;
    m_noteScope->setObjectName("ai_note_scope");
    m_noteScope->setPlaceholderText(T("Gilt für (leer = überall, z. B. Gaming, 9:16)"));
    m_noteScope->setMaxLength(int(AiMemory::kMaxScope));
    m_noteScope->setClearButtonEnabled(true);
    m_noteScope->setMinimumWidth(60);
    m_noteScope->setToolTip(T("Bereich, für den diese Notiz gilt (leer = überall)"));
    metaRow->addWidget(m_noteKind);
    metaRow->addWidget(m_noteScope, 1);
    layout->addWidget(m_noteEditor);
    connect(m_noteKind, &QComboBox::currentIndexChanged, this, &AiMemoryDialog::applyNoteMeta);
    connect(m_noteScope, &QLineEdit::textChanged, this, &AiMemoryDialog::applyNoteMeta);

    auto* noteButtons = new QHBoxLayout;
    noteButtons->setContentsMargins(0, 0, 0, 0);
    noteButtons->setSpacing(6);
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
    m_clearPrefs = new QPushButton(T("Vorlieben löschen…"));
    m_clearPrefs->setObjectName("ai_notes_clear_preferences");
    m_clearPrefs->setAutoDefault(false);
    m_clearPrefs->setToolTip(T("Alle gelernten Vorlieben („Mag ich“ / „Vermeiden“) löschen; normale Notizen und Regeln bleiben."));
    connect(m_clearPrefs, &QPushButton::clicked, this, &AiMemoryDialog::clearPreferences);
    noteButtons->addWidget(m_delete);
    noteButtons->addWidget(m_clearPrefs);
    noteButtons->addStretch(1);
    layout->addLayout(noteButtons);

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
    Touch::narrowForPhone(this, 310); // keeps long check-box texts and narrow layouts usable at 360 px width
    resize(520, m_suggestBox ? 780 : 620);
}

void AiMemoryDialog::populateNotes()
{
    m_notes->clear();
    for (const AiMemory::Note& n : m_opened.list) {
        auto* item = new QListWidgetItem(n.text, m_notes);
        item->setData(kRoleId, n.id);
        item->setData(kRoleKind, int(n.kind));
        item->setData(kRoleScope, n.scope);
        item->setData(kRoleSavedScope, n.scope);
        item->setData(kRoleDate, n.date);
        item->setData(kRoleRawKind, n.rawKind);
        if (!n.isUnknownKind()) item->setFlags(item->flags() | Qt::ItemIsEditable);
        refreshItemToolTip(item);
    }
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
    int prefCount = 0;
    for (int i = 0; i < m_notes->count(); ++i)
        if (isLearnedPreference(AiMemory::Kind(m_notes->item(i)->data(kRoleKind).toInt()))) ++prefCount;
    m_empty->setVisible(!any);
    m_resting->setVisible(prefCount > 0 && !AiMemory::adaptEnabled());
    m_notes->setVisible(any);
    m_noteEditor->setVisible(any);
    m_delete->setVisible(any);
    m_clearPrefs->setVisible(any);
    m_notes->setEnabled(m_enabled->isChecked());
    m_delete->setEnabled(m_enabled->isChecked() && !m_notes->selectedItems().isEmpty());
    m_clearPrefs->setEnabled(m_enabled->isChecked() && prefCount > 0);
    updateNoteEditor();
}

void AiMemoryDialog::refreshItemToolTip(QListWidgetItem* item) const
{
    if (!item) return;
    const auto kind = AiMemory::Kind(item->data(kRoleKind).toInt());
    const QString rawKind = item->data(kRoleRawKind).toString();
    const QString scope = item->data(kRoleScope).toString().simplified();
    const QDate date = item->data(kRoleDate).toDate();
    QStringList parts;
    if (kind != AiMemory::Kind::Note) parts << kindLabel(kind, rawKind);
    if (!scope.isEmpty()) parts << T("Gilt für: %1").arg(scope);
    if (kind != AiMemory::Kind::Unknown)
        parts << (date.isValid() ? T("Gemerkt am %1. Doppelklick zum Ändern.").arg(QLocale().toString(date, QLocale::ShortFormat))
                                 : T("Doppelklick zum Ändern."));
    item->setToolTip(parts.join(QStringLiteral(" · ")));
}

void AiMemoryDialog::updateNoteEditor()
{
    const QList<QListWidgetItem*> sel = m_notes->selectedItems();
    const bool single = m_enabled->isChecked() && sel.size() == 1;
    const QSignalBlocker bk(m_noteKind), bs(m_noteScope);
    // Remove any temporary unknown-kind item from a previously selected note
    for (int i = m_noteKind->count() - 1; i >= 0; --i)
        if (m_noteKind->itemData(i).toInt() == int(AiMemory::Kind::Unknown)) m_noteKind->removeItem(i);
    if (single) {
        const QListWidgetItem* item = sel.first();
        const auto kind = AiMemory::Kind(item->data(kRoleKind).toInt());
        const QString rawKind = item->data(kRoleRawKind).toString();
        const QString scope = item->data(kRoleScope).toString();
        if (kind == AiMemory::Kind::Unknown) {
            m_noteKind->addItem(kindLabel(kind, rawKind), int(AiMemory::Kind::Unknown));
            m_noteKind->setCurrentIndex(m_noteKind->count() - 1);
            m_noteKind->setEnabled(false);
            m_noteScope->setText(scope);
            m_noteScope->setEnabled(false);
        } else {
            m_noteKind->setEnabled(true);
            m_noteKind->setCurrentIndex(std::max(0, m_noteKind->findData(int(kind))));
            m_noteScope->setText(scope);
            m_noteScope->setEnabled(isLearnedPreference(kind));
        }
    } else {
        m_noteKind->setCurrentIndex(0);
        m_noteKind->setEnabled(false);
        m_noteScope->clear();
        m_noteScope->setEnabled(false);
    }
}

void AiMemoryDialog::applyNoteMeta()
{
    const QList<QListWidgetItem*> sel = m_notes->selectedItems();
    if (sel.size() != 1) return;
    QListWidgetItem* item = sel.first();
    const auto oldKind = AiMemory::Kind(item->data(kRoleKind).toInt());
    const auto newKind = AiMemory::Kind(m_noteKind->currentData().toInt());
    if (oldKind == AiMemory::Kind::Unknown || newKind == AiMemory::Kind::Unknown) return;
    item->setData(kRoleKind, int(newKind));
    const bool wasPref = isLearnedPreference(oldKind);
    const bool pref = isLearnedPreference(newKind);
    if (!pref) {
        if (wasPref) item->setData(kRoleSavedScope, item->data(kRoleScope).toString());
        const QSignalBlocker bs(m_noteScope);
        m_noteScope->clear();
        m_noteScope->setEnabled(false);
        item->setData(kRoleScope, QString());
    } else if (!wasPref) {
        const QString restored = item->data(kRoleSavedScope).toString().simplified();
        const QSignalBlocker bs(m_noteScope);
        m_noteScope->setText(restored);
        m_noteScope->setEnabled(true);
        item->setData(kRoleScope, restored);
    } else {
        const QString sc = m_noteScope->text().simplified();
        m_noteScope->setEnabled(true);
        item->setData(kRoleScope, sc);
        item->setData(kRoleSavedScope, sc);
    }
    refreshItemToolTip(item);
    m_notes->doItemsLayout();
    m_notes->viewport()->update();
    // Update preference UI without resetting the line edit cursor
    int prefCount = 0;
    for (int i = 0; i < m_notes->count(); ++i)
        if (isLearnedPreference(AiMemory::Kind(m_notes->item(i)->data(kRoleKind).toInt()))) ++prefCount;
    m_resting->setVisible(prefCount > 0 && !AiMemory::adaptEnabled());
    m_clearPrefs->setEnabled(m_enabled->isChecked() && prefCount > 0);
}

void AiMemoryDialog::clearPreferences()
{
    QList<QListWidgetItem*> prefs;
    for (int i = 0; i < m_notes->count(); ++i)
        if (isLearnedPreference(AiMemory::Kind(m_notes->item(i)->data(kRoleKind).toInt())))
            prefs << m_notes->item(i);
    if (prefs.isEmpty()) return;
    const QString question = prefs.size() == 1
                                 ? T("Die gelernte Vorliebe löschen? Normale Notizen und Regeln bleiben.")
                                 : T("Alle %1 gelernten Vorlieben löschen? Normale Notizen und Regeln bleiben.").arg(prefs.size());
    if (QMessageBox::question(this, T("Vorlieben löschen"), question, QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        != QMessageBox::Yes)
        return;
    for (const QListWidgetItem* item : prefs) m_clearedPrefIds.insert(item->data(kRoleId).toInt());
    qDeleteAll(prefs);
    updateState();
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
    const auto openedNote = [this](int id) -> const AiMemory::Note* {
        for (const AiMemory::Note& n : m_opened.list)
            if (n.id == id) return &n;
        return nullptr;
    };
    QString err;
    const auto failed = [&] {
        m_message->setText(T("Nicht gespeichert: %1").arg(err));
        m_message->show();
    };
    m_message->hide();
    // 1. Check all input first so a validation refusal writes nothing
    for (int i = 0; i < m_notes->count(); ++i) {
        const QListWidgetItem* item = m_notes->item(i);
        const AiMemory::Note* was = openedNote(item->data(kRoleId).toInt());
        const QString txt = item->text().simplified();
        if (const qsizetype n = txt.size(); n > AiMemory::kMaxNote && (!was || txt != was->text)) {
            m_notes->setCurrentRow(i);
            m_message->setText(T("Diese Notiz ist zu lang: %1 von höchstens %2 Zeichen").arg(n).arg(AiMemory::kMaxNote));
            m_message->show();
            return;
        }
        const auto kind = AiMemory::Kind(item->data(kRoleKind).toInt());
        const QString sc = isLearnedPreference(kind) || kind == AiMemory::Kind::Unknown
                               ? item->data(kRoleScope).toString().simplified()
                               : (was && was->kind == AiMemory::Kind::Note ? was->scope : QString());
        if (const qsizetype n = sc.size(); n > AiMemory::kMaxScope && (!was || sc != was->scope)) {
            m_notes->setCurrentRow(i);
            m_message->setText(T("Der Bereich dieser Notiz ist zu lang: %1 von höchstens %2 Zeichen").arg(n).arg(AiMemory::kMaxScope));
            m_message->show();
            return;
        }
    }
    if (m_general.tooLong() || m_project.tooLong()) return; // (OK is off then)

    // 2. Write rules first, updating the baseline immediately so a retry compares against what is on disk
    if (const QString rules = m_general.text(); rules != m_general.opened) {
        if (!AiMemory::setRules(rules, &err)) return failed();
        m_general.opened = rules;
        m_changed = true;
    }

    // 3. Write notes as ONE atomic batch last; guard text/scope edits with expectedKind so a concurrent kind change on
    //    disk keeps the disk version instead of leaking edited preference text into an ordinary note
    const std::optional<bool> newEnabled =
        m_enabled->isChecked() != m_opened.enabled ? std::optional<bool>(m_enabled->isChecked()) : std::nullopt;
    QVector<AiMemory::NoteEdit> edits;
    for (const AiMemory::Note& n : m_opened.list) {
        QListWidgetItem* found = nullptr;
        for (int i = 0; i < m_notes->count(); ++i)
            if (m_notes->item(i)->data(kRoleId).toInt() == n.id) {
                found = m_notes->item(i);
                break;
            }
        if (!found) {
            AiMemory::NoteEdit e;
            e.id = n.id;
            e.remove = true;
            e.onlyIfPreference = m_clearedPrefIds.contains(n.id);
            edits << e;
            continue;
        }
        const QString text = found->text().simplified();
        if (text.isEmpty()) {
            AiMemory::NoteEdit e;
            e.id = n.id;
            e.remove = true;
            edits << e;
            continue;
        }
        const auto kind = AiMemory::Kind(found->data(kRoleKind).toInt());
        const QString scope = isLearnedPreference(kind) || kind == AiMemory::Kind::Unknown
                                  ? found->data(kRoleScope).toString().simplified()
                                  : (n.kind == AiMemory::Kind::Note ? n.scope : QString());
        AiMemory::NoteEdit e;
        e.id = n.id;
        if (text != n.text) e.text = text;
        if (kind != n.kind) e.kind = kind;
        if (scope != n.scope) e.scope = scope;
        if (e.text || (e.scope && isLearnedPreference(kind))) e.expectedKind = n.kind;
        if (e.text || e.kind || e.scope) edits << e;
    }
    if (newEnabled || !edits.isEmpty()) {
        QString code;
        QVector<int> skipped;
        if (!AiMemory::applyEdits(newEnabled, edits, &err, &code, &skipped)) return failed();
        if (newEnabled || skipped.size() < edits.size()) m_changed = true;
        m_clearedPrefIds.clear();
        if (!skipped.isEmpty()) {
            m_opened = AiMemory::notes();
            m_enabled->setChecked(m_opened.enabled);
            populateNotes();
            updateState();
            m_message->setText(skipped.size() == 1
                                   ? T("Eine Notiz wurde anderswo geändert – die Liste wurde neu geladen.")
                                   : T("Mindestens eine Notiz wurde anderswo geändert – die Liste wurde neu geladen."));
            m_message->show();
            return;
        }
        if (newEnabled) m_opened.enabled = *newEnabled;
        for (const AiMemory::NoteEdit& e : edits) {
            auto it = std::find_if(m_opened.list.begin(), m_opened.list.end(),
                                   [&e](const AiMemory::Note& m) { return m.id == e.id; });
            if (it == m_opened.list.end()) continue;
            if (e.remove) {
                m_opened.list.erase(it);
            } else {
                if (e.text) it->text = *e.text;
                if (e.kind) it->kind = *e.kind;
                if (e.scope) it->scope = *e.scope;
            }
        }
    }
    // (a suggestion replaced by a newer one meanwhile: that one waits for the next time)
    if (m_suggestion != Suggestion::None && !m_suggestionDropped) {
        if (!AiMemory::dropSuggestion(m_suggested, &err)) return failed();
        m_suggestionDropped = true;
    }
    // The project's rules written or accepted here hold from now on; foreign ones left alone do not. Last: nothing can
    // fail (and be cancelled) after it
    if (!m_accept || m_accept->isChecked())
        if (!AiMemory::trustProjectRules(m_project.text(), &err)) return failed();
    QDialog::accept();
}
