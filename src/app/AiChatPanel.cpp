// SPDX-License-Identifier: AGPL-3.0-only
#include "app/AiChatPanel.h"

#include "app/AiChatVoice.h"
#include "app/Theme.h"
#include "core/AiMemory.h"
#include "core/I18n.h"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QCursor>
#include <QDir>
#include <QFile>
#include <QFormLayout>
#include <QGridLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QTextCursor>
#include <QTimer>
#include <QToolButton>
#include <QUuid>
#include <QSslSocket>
#include <QVBoxLayout>

#include <cmath>

namespace {
QIcon sendIcon(bool stop); // the round send/stop button (below)
QIcon micIcon(AiChatPanel::VoiceState state, float pulse, float level); // the round voice input button (below)

QString defaultInputPlaceholder()
{
    return T("Was soll die KI tun? (Enter sendet, Umschalt+Enter: neue Zeile)");
}
}

namespace {

using Entry = AiChat::Entry;

QString tokens(qint64 n)
{
    if (n < 10000) return QLocale().toString(n);
    return QString::number(n / 1000.0, 'f', 1).replace('.', I18n::decimalPoint()) + " k";
}

QLabel* dimLabel(const QString& text = {})
{
    auto* l = new QLabel(text);
    l->setWordWrap(true);
    l->setStyleSheet(QString("color: %1;").arg(Theme::textDim.name()));
    return l;
}

// Enter sends, Shift+Enter is a new line; grows with the text up to a few lines
class ChatInput : public QPlainTextEdit {
public:
    std::function<void()> submit;
    ChatInput()
    {
        setTabChangesFocus(true);
        connect(this, &QPlainTextEdit::textChanged, this, [this] { fit(); });
        fit();
    }

protected:
    void keyPressEvent(QKeyEvent* e) override
    {
        if ((e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) && !(e->modifiers() & Qt::ShiftModifier)) {
            if (submit) submit();
            return;
        }
        QPlainTextEdit::keyPressEvent(e);
    }
    void resizeEvent(QResizeEvent* e) override
    {
        QPlainTextEdit::resizeEvent(e);
        fit();
    }

private:
    void fit()
    {
        const int line = fontMetrics().lineSpacing();
        const int lines = std::clamp(int(document()->size().height()), 2, 7);
        setFixedHeight(lines * line + 2 * int(document()->documentMargin()) + frameWidth() * 2 + 4);
    }
};

// The picture bigger in a window of its own; a click or Escape closes it. Not a Qt::Popup: on X11 a popup grabs
// mouse and keyboard, and one opened from a mouse press here never let go (the whole desktop stopped answering).
class PictureWindow : public QLabel {
public:
    PictureWindow(const QImage& image, QWidget* parent) : QLabel(parent, Qt::Dialog)
    {
        setAttribute(Qt::WA_DeleteOnClose);
        setWindowTitle(T("KI-Chat"));
        setToolTip({});
        const QScreen* s = parent->screen();
        const QRect area = s ? s->availableGeometry() : QRect(0, 0, 1280, 720);
        const QSize fit = image.size().boundedTo(area.size() * 0.8); // never larger than the picture itself
        setPixmap(QPixmap::fromImage(image.scaled(fit, Qt::KeepAspectRatio, Qt::SmoothTransformation)));
        adjustSize();
        QPoint at = QCursor::pos() - QPoint(width() / 2, height() / 2);
        at.setX(std::clamp(at.x(), area.left(), std::max(area.left(), area.right() - width())));
        at.setY(std::clamp(at.y(), area.top(), std::max(area.top(), area.bottom() - height())));
        move(at);
    }

protected:
    void mouseReleaseEvent(QMouseEvent*) override { close(); }
    void keyPressEvent(QKeyEvent* e) override
    {
        if (e->key() == Qt::Key_Escape) close();
        else QLabel::keyPressEvent(e);
    }
};

// A picture of a tool answer: a click shows it bigger
class Thumbnail : public QLabel {
public:
    explicit Thumbnail(const QImage& image) : m_image(image)
    {
        setPixmap(QPixmap::fromImage(image.scaled(132, 76, Qt::KeepAspectRatio, Qt::SmoothTransformation)));
        setCursor(Qt::PointingHandCursor);
        setToolTip(T("Klick: größer zeigen"));
        setStyleSheet(QString("border: 1px solid %1;").arg(Theme::border.name()));
    }

protected:
    void mouseReleaseEvent(QMouseEvent* e) override
    {
        if (e->button() != Qt::LeftButton || !rect().contains(e->position().toPoint())) return;
        auto* big = new PictureWindow(m_image, window());
        big->show();
        big->raise();
        big->activateWindow();
    }

private:
    QImage m_image;
};

// What the chat list holds: one widget per entry, updated when the entry changes
class EntryWidget : public QWidget {
public:
    virtual void set(const Entry& e) = 0;
};

// One entry of the chat (all kinds but plans)
class EntryView : public EntryWidget {
public:
    explicit EntryView(Entry::Kind kind)
    {
        auto* lay = new QVBoxLayout(this);
        lay->setContentsMargins(0, 0, 0, 0);
        lay->setSpacing(3);
        if (kind == Entry::Kind::Tool) {
            m_head = new QPushButton;
            m_head->setFlat(true);
            m_head->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
            m_head->setCursor(Qt::PointingHandCursor);
            setHeadColor(Theme::textDim);
            m_head->setFocusPolicy(Qt::NoFocus);
            lay->addWidget(m_head);
            m_details = new QLabel;
            m_details->setWordWrap(true);
            m_details->setTextInteractionFlags(Qt::TextSelectableByMouse);
            m_details->setTextFormat(Qt::PlainText);
            QFont mono("monospace");
            mono.setStyleHint(QFont::Monospace);
            mono.setPointSizeF(std::max(7.0, font().pointSizeF() - 1));
            m_details->setFont(mono);
            m_details->setStyleSheet(QString("QLabel { background: %1; color: %2; padding: 4px; }")
                                         .arg(Theme::well.name(), Theme::textDim.name()));
            m_details->hide();
            lay->addWidget(m_details);
            m_images = new QWidget;
            m_grid = new QGridLayout(m_images);
            m_grid->setContentsMargins(14, 0, 0, 0);
            m_grid->setSpacing(4);
            m_images->hide();
            lay->addWidget(m_images);
            QObject::connect(m_head, &QPushButton::clicked, m_head, [this] {
                m_open = !m_open;
                m_details->setVisible(m_open);
                updateHead();
            });
            return;
        }
        m_text = new QLabel;
        m_text->setWordWrap(true);
        m_text->setTextInteractionFlags(Qt::TextBrowserInteraction);
        m_text->setOpenExternalLinks(true);
        switch (kind) {
        case Entry::Kind::User:
            m_text->setTextFormat(Qt::PlainText);
            m_text->setStyleSheet(QString("QLabel { background: %1; color: %2; border-radius: 6px; padding: 6px 8px; }")
                                      .arg(Theme::control.name(), Theme::text.name()));
            break;
        case Entry::Kind::Assistant:
            m_text->setTextFormat(Qt::MarkdownText);
            m_text->setStyleSheet(QString("QLabel { color: %1; padding: 2px 2px; }").arg(Theme::text.name()));
            break;
        case Entry::Kind::Notice:
            m_text->setTextFormat(Qt::PlainText);
            m_text->setStyleSheet(QString("QLabel { color: %1; font-style: italic; }").arg(Theme::textDim.name()));
            break;
        case Entry::Kind::Error:
            m_text->setTextFormat(Qt::PlainText);
            m_text->setStyleSheet(QString("QLabel { color: %1; }").arg(Theme::warning.name()));
            break;
        case Entry::Kind::Tool:
        case Entry::Kind::Change: // (ChangeLine)
        case Entry::Kind::Plan: break; // (PlanCard)
        }
        lay->addWidget(m_text);
    }

    void set(const Entry& e) override
    {
        m_entry = e;
        if (m_text) {
            m_text->setText(e.kind == Entry::Kind::Error ? "⚠ " + e.text : e.text);
            // An answer that turned out to be tool calls written as text (AiChat) is not shown; never a window of its
            // own (set() comes before the view is in the list)
            if (e.text.isEmpty()) hide();
            else if (parentWidget() && isHidden()) show();
            return;
        }
        // Long answers (a project's clip list …): the start; the model got its own cut version (AiChat::capped)
        m_details->setText(e.details.size() > 6000 ? e.details.left(6000) + "\n…" : e.details);
        updateHead();
        // New pictures only (the old ones stay)
        for (int i = m_shown; i < e.images.size(); ++i) m_grid->addWidget(new Thumbnail(e.images[i]), i / 3, i % 3);
        m_shown = int(e.images.size());
        m_images->setVisible(m_shown > 0);
    }

private:
    void updateHead()
    {
        QString state;
        switch (m_entry.state) {
        case Entry::State::Running:
            state = m_entry.percent >= 0 ? QString("… %1 %").arg(m_entry.percent) : QString("…");
            break;
        case Entry::State::Done: state = "✓"; break;
        case Entry::State::Failed: state = "✕"; break;
        case Entry::State::Stopped: state = "■"; break;
        }
        const QString arrow = m_open ? "▾" : "▸";
        const bool running = m_entry.state == Entry::State::Running;
        m_head->setText(QString("%1 %2  %3").arg(arrow, running ? QString() : state, m_entry.summary).simplified()
                        + (running ? "  " + state : QString()));
        m_head->setToolTip(m_entry.summary + "\n" + T("Klick: Aufruf und Antwort zeigen"));
        if (m_entry.state == Entry::State::Failed) setHeadColor(Theme::warning);
    }

    void setHeadColor(const QColor& c)
    {
        m_head->setStyleSheet(QString("QPushButton { text-align: left; color: %1; border: none; background: transparent; "
                                      "padding: 1px 2px; } QPushButton:hover { color: %2; }")
                                  .arg(c.name(), Theme::text.name()));
    }

    Entry m_entry;
    QLabel* m_text = nullptr;
    QPushButton* m_head = nullptr;
    QLabel* m_details = nullptr;
    QWidget* m_images = nullptr;
    QGridLayout* m_grid = nullptr;
    int m_shown = 0;
    bool m_open = false;
};

// A plan of the AI (plan mode): its steps with their reasons and what each changes, a tick per step, "Run" / "Discard".
// Nothing is changed until the user runs it (one undo step); after that the card shows what became of it.
// A setting or switch the AI changed: "KI: Ton beim Scrubben aus · Rückgängig" (settings are not in the project's
// undo history, so the line has its own button; gone once undone)
class ChangeLine : public EntryWidget {
public:
    std::function<void(int token)> undo;

    ChangeLine()
    {
        setObjectName("ai_change");
        auto* lay = new QHBoxLayout(this);
        lay->setContentsMargins(2, 0, 0, 0);
        lay->setSpacing(4);
        m_text = new QLabel;
        m_text->setObjectName("ai_change_text");
        m_text->setWordWrap(true);
        m_text->setTextFormat(Qt::PlainText);
        m_text->setStyleSheet(QString("QLabel { color: %1; }").arg(Theme::textDim.name()));
        lay->addWidget(m_text, 1);
        m_undo = new QPushButton(T("Rückgängig"));
        m_undo->setObjectName("ai_change_undo");
        m_undo->setFlat(true);
        m_undo->setCursor(Qt::PointingHandCursor);
        m_undo->setFocusPolicy(Qt::NoFocus);
        m_undo->setToolTip(T("Diese Änderung der KI zurücknehmen (Einstellungen liegen nicht im Rückgängig-Verlauf des "
                             "Projekts)"));
        m_undo->setStyleSheet(QString("QPushButton { color: %1; border: none; background: transparent; padding: 1px 4px; "
                                      "text-decoration: underline; } QPushButton:hover { color: %2; }")
                                  .arg(Theme::primary.name(), Theme::text.name()));
        QObject::connect(m_undo, &QPushButton::clicked, this, [this] {
            if (undo) undo(m_token);
        });
        lay->addWidget(m_undo, 0, Qt::AlignTop);
    }

    void set(const Entry& e) override
    {
        m_token = e.change;
        const bool open = e.state == Entry::State::Running;
        m_text->setText(open ? e.text + " ·" : e.text);
        m_undo->setVisible(open);
        if (m_token < 0) m_undo->setToolTip(T("Diese Notiz der KI wieder löschen"));
        if (m_token == AiChat::kSuggestion) {
            m_undo->setText(T("Ansehen…"));
            m_undo->setToolTip(T("Den Vorschlag lesen und übernehmen oder verwerfen. Vorher gilt er nicht."));
        }
    }

private:
    QLabel* m_text = nullptr;
    QPushButton* m_undo = nullptr;
    int m_token = 0;
};

class PlanCard : public EntryWidget {
public:
    std::function<void(const QString& id, const QVector<int>& steps)> run;
    std::function<void(const QString& id)> discard;

    PlanCard()
    {
        setObjectName("ai_plan");
        setAttribute(Qt::WA_StyledBackground);
        setStyleSheet(QString("#ai_plan { background: %1; border: 1px solid %2; border-radius: 4px; }")
                          .arg(Theme::mix(Theme::panel, Theme::primary, 0.12).name(), Theme::border.name()));
        auto* lay = new QVBoxLayout(this);
        lay->setContentsMargins(8, 6, 8, 6);
        lay->setSpacing(4);
        m_title = new QLabel;
        m_title->setObjectName("ai_plan_title");
        m_title->setStyleSheet("font-weight: 600;");
        m_title->setWordWrap(true);
        lay->addWidget(m_title);
        m_steps = new QVBoxLayout;
        m_steps->setSpacing(2);
        lay->addLayout(m_steps);
        m_state = new QLabel;
        m_state->setObjectName("ai_plan_state");
        m_state->setWordWrap(true);
        m_state->hide();
        lay->addWidget(m_state);
        auto* buttons = new QHBoxLayout;
        m_run = new QPushButton(T("Ausführen"));
        m_run->setObjectName("ai_plan_run");
        m_run->setToolTip(T("Die angehakten Schritte ausführen (ein Rückgängig-Schritt)"));
        m_discard = new QPushButton(T("Verwerfen"));
        m_discard->setObjectName("ai_plan_discard");
        m_discard->setToolTip(T("Den Plan verwerfen: nichts davon geschieht"));
        QObject::connect(m_run, &QPushButton::clicked, this, [this] {
            if (run) run(m_id, chosen());
        });
        QObject::connect(m_discard, &QPushButton::clicked, this, [this] {
            if (discard) discard(m_id);
        });
        buttons->addWidget(m_run);
        buttons->addWidget(m_discard);
        buttons->addStretch(1);
        lay->addLayout(buttons);
    }

    void set(const Entry& e) override
    {
        m_entry = e;
        if (m_id != e.plan["id"].toString()) build(e.plan);
        const bool open = e.state == Entry::State::Running;
        for (QCheckBox* box : std::as_const(m_boxes)) {
            box->setEnabled(open);
            if (e.state == Entry::State::Done) box->setChecked(e.ran.contains(box->property("step").toInt()));
        }
        QString state;
        QColor color = Theme::textDim;
        switch (e.state) {
        case Entry::State::Running: break;
        case Entry::State::Done: {
            QStringList ran;
            for (int n : e.ran) ran << QString::number(n);
            state = (ran.size() == 1 ? T("Ausgeführt: Schritt %1 (ein Rückgängig-Schritt).")
                                     : T("Ausgeführt: Schritte %1 (ein Rückgängig-Schritt)."))
                        .arg(ran.join(", "));
            break;
        }
        case Entry::State::Stopped: state = T("Verworfen: nichts davon wurde ausgeführt."); break;
        case Entry::State::Failed:
            state = e.text;
            color = Theme::warning;
            break;
        }
        m_state->setText(state);
        m_state->setStyleSheet(QString("QLabel { color: %1; font-style: italic; }").arg(color.name()));
        m_state->setVisible(!state.isEmpty());
        m_run->setVisible(open);
        m_discard->setVisible(open);
        updateButtons();
    }

    void setBusy(bool busy)
    {
        m_busy = busy;
        updateButtons();
    }

private:
    void build(const QJsonObject& plan)
    {
        m_id = plan["id"].toString();
        qDeleteAll(m_rows);
        m_rows.clear();
        m_boxes.clear();
        const QJsonArray steps = plan["steps"].toArray();
        m_title->setText(steps.size() == 1 ? T("Plan %1 · 1 Schritt").arg(m_id) : T("Plan %1 · %2 Schritte").arg(m_id).arg(steps.size()));
        m_title->setToolTip(T("Nichts ist bisher geändert. Hake an, was geschehen soll."));
        for (const QJsonValue& v : steps) {
            const QJsonObject s = v.toObject();
            const int n = s["n"].toInt();
            auto* row = new QWidget;
            auto* rl = new QVBoxLayout(row);
            rl->setContentsMargins(0, 0, 0, 0);
            rl->setSpacing(0);
            const QString why = s["why"].toString().trimmed();
            const QString op = s["op"].toObject()["op"].toString();
            auto* box = new QCheckBox(QString("%1. %2").arg(n).arg(why.isEmpty() ? op : why));
            box->setObjectName(QString("ai_plan_step_%1").arg(n));
            box->setProperty("step", n);
            box->setChecked(true);
            box->setToolTip(QString::fromUtf8(QJsonDocument(s["op"].toObject()).toJson(QJsonDocument::Indented)));
            QObject::connect(box, &QCheckBox::toggled, this, [this] { updateButtons(); });
            rl->addWidget(box);
            // What it changes, in the user's words (the op's name stays: it is what the tool line shows)
            const QJsonObject c = s["changes"].toObject();
            const QString counts = T("%1: %2 neu, %3 geändert, %4 entfernt")
                                       .arg(op)
                                       .arg(c["added"].toArray().size())
                                       .arg(c["changed"].toArray().size())
                                       .arg(c["removed"].toArray().size());
            QLabel* detail = dimLabel(counts);
            detail->setContentsMargins(22, 0, 0, 0);
            rl->addWidget(detail);
            m_steps->addWidget(row);
            m_rows << row;
            m_boxes << box;
        }
    }

    QVector<int> chosen() const
    {
        QVector<int> out;
        for (const QCheckBox* box : m_boxes)
            if (box->isChecked()) out << box->property("step").toInt();
        return out;
    }

    void updateButtons()
    {
        const bool open = m_entry.state == Entry::State::Running;
        m_run->setEnabled(open && !m_busy && !chosen().isEmpty());
        m_discard->setEnabled(open && !m_busy);
    }

    Entry m_entry;
    QString m_id;
    QLabel* m_title = nullptr;
    QVBoxLayout* m_steps = nullptr;
    QLabel* m_state = nullptr;
    QPushButton* m_run = nullptr;
    QPushButton* m_discard = nullptr;
    QVector<QWidget*> m_rows;
    QVector<QCheckBox*> m_boxes;
    bool m_busy = false;
};

} // namespace

AiChatPanel::AiChatPanel(AiChat* chat, QWidget* parent) : QWidget(parent), m_chat(chat)
{
    setObjectName("Panel"); // the panels' background
    setMinimumWidth(260);
    m_pages = new QStackedWidget;
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    // Header like the other panels: title, provider and model, menu
    auto* header = m_header = new QWidget;
    header->setObjectName("ai_chat_header");
    header->setAttribute(Qt::WA_StyledBackground);
    header->setStyleSheet(QString("#ai_chat_header { background: %1; }").arg(Theme::panelHeader.name()));
    auto* head = new QHBoxLayout(header);
    head->setContentsMargins(0, 0, 4, 0);
    head->setSpacing(4);
    auto* title = m_headerTitle = new QLabel(T("KI"));
    title->setObjectName("PanelTitle");
    m_provider = dimLabel();
    m_provider->setWordWrap(false);
    m_provider->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_menuButton = new QToolButton;
    m_menuButton->setText("⋯");
    m_menuButton->setAutoRaise(true);
    m_menuButton->setPopupMode(QToolButton::InstantPopup);
    m_menuButton->setToolTip(T("Mehr"));
    auto* menu = new QMenu(m_menuButton);
    menu->addAction(T("Neuer Chat"), this, [this] { m_chat->clear(); });
    menu->addAction(T("Chat kopieren"), this, [this] { QApplication::clipboard()->setText(m_chat->transcript()); });
    menu->addSeparator();
    m_left = menu->addAction(T("Links andocken"), this, [this] { emit sideRequested(true); });
    m_right = menu->addAction(T("Rechts andocken"), this, [this] { emit sideRequested(false); });
    m_left->setCheckable(true);
    m_right->setCheckable(true);
    m_right->setChecked(true);
    menu->addSeparator();
    m_adapt = menu->addAction(T("KI an mich anpassen"));
    m_adapt->setObjectName("ai_adapt_to_me");
    m_adapt->setCheckable(true);
    m_adapt->setChecked(AiMemory::adaptEnabled());
    connect(m_adapt, &QAction::toggled, this, &AiChatPanel::adaptToggled);
    connect(menu, &QMenu::aboutToShow, this, [this] { setAdaptEnabled(AiMemory::adaptEnabled()); });
    menu->addAction(T("Regeln und Notizen…"), this, &AiChatPanel::memoryRequested);
    menu->addAction(T("Einstellungen…"), this, &AiChatPanel::settingsRequested);
    menu->addAction(T("Ausblenden"), this, &AiChatPanel::hideRequested);
    m_menuButton->setMenu(menu);
    head->addWidget(title);
    head->addWidget(m_provider, 1);
    head->addWidget(m_menuButton);
    outer->addWidget(header);
    outer->addWidget(m_pages, 1);

    // ---- Chat page ----
    auto* page = new QWidget;
    auto* lay = new QVBoxLayout(page);
    lay->setContentsMargins(6, 6, 6, 6);
    lay->setSpacing(6);

    m_scroll = new QScrollArea;
    m_scroll->setWidgetResizable(true);
    m_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_scroll->setFrameShape(QFrame::NoFrame);
    m_list = new QWidget;
    m_list->setObjectName("ai_chat_list");
    m_listLayout = new QVBoxLayout(m_list);
    m_listLayout->setContentsMargins(2, 2, 6, 2);
    m_listLayout->setSpacing(8);
    m_empty = dimLabel(T("Sag der KI, was sie tun soll – zum Beispiel „Entferne alle Pausen länger als eine Sekunde“ "
                         "oder „Mach daraus ein 30-Sekunden-Video im Hochformat“. Sie arbeitet direkt in deinem "
                         "offenen Projekt; jede Änderung kannst du rückgängig machen."));
    m_listLayout->addWidget(m_empty);
    m_working = new QLabel(T("Die KI arbeitet …"));
    m_working->setObjectName("ai_working");
    m_working->setWordWrap(true);
    m_working->setStyleSheet(QString("QLabel { color: %1; font-style: italic; }").arg(Theme::textDim.name()));
    m_working->hide();
    m_listLayout->addWidget(m_working);
    m_listLayout->addStretch(1);
    m_scroll->setWidget(m_list);
    lay->addWidget(m_scroll, 1);
    // Stays at the newest message unless the user scrolled up
    QScrollBar* bar = m_scroll->verticalScrollBar();
    connect(bar, &QScrollBar::valueChanged, this, [this, bar](int v) { m_follow = v >= bar->maximum() - 4; });
    connect(bar, &QScrollBar::rangeChanged, this, [this, bar](int, int max) {
        if (m_follow) bar->setValue(max);
    });

    // Review mode: accept or discard what the request changed
    m_approval = new QWidget;
    m_approval->setObjectName("ai_approval");
    m_approval->setAttribute(Qt::WA_StyledBackground);
    m_approval->setStyleSheet(QString("#ai_approval { background: %1; border: 1px solid %2; border-radius: 4px; }")
                                  .arg(Theme::mix(Theme::panel, Theme::primary, 0.18).name(), Theme::border.name()));
    auto* al = new QVBoxLayout(m_approval);
    al->setContentsMargins(8, 6, 8, 6);
    m_approvalText = new QLabel;
    m_approvalText->setWordWrap(true);
    al->addWidget(m_approvalText);
    auto* ab = new QHBoxLayout;
    auto* accept = new QPushButton(T("Übernehmen"));
    accept->setObjectName("ai_accept");
    accept->setToolTip(T("Alle Änderungen dieser Anfrage behalten (ein Rückgängig-Schritt)"));
    auto* discard = new QPushButton(T("Verwerfen"));
    discard->setObjectName("ai_discard");
    discard->setToolTip(T("Alle Änderungen dieser Anfrage zurücknehmen"));
    connect(accept, &QPushButton::clicked, this, &AiChatPanel::approved);
    connect(discard, &QPushButton::clicked, this, &AiChatPanel::discarded);
    ab->addWidget(accept);
    ab->addWidget(discard);
    ab->addStretch(1);
    al->addLayout(ab);
    m_approval->hide();
    lay->addWidget(m_approval);

    // Inline voice input notice (missing whisper model with Extensions button, or mic/device error)
    m_voiceNotice = new QWidget;
    m_voiceNotice->setObjectName("ai_voice_notice");
    auto* vnl = new QVBoxLayout(m_voiceNotice);
    vnl->setContentsMargins(2, 0, 2, 0);
    vnl->setSpacing(4);
    m_voiceMessage = new QLabel;
    m_voiceMessage->setObjectName("ai_voice_message");
    m_voiceMessage->setWordWrap(true);
    m_voiceMessage->setTextFormat(Qt::PlainText);
    m_voiceMessage->setStyleSheet(QString("QLabel { color: %1; }").arg(Theme::warning.name()));
    vnl->addWidget(m_voiceMessage);
    m_voiceExtensions = new QPushButton(T("Erweiterungen öffnen…"));
    m_voiceExtensions->setObjectName("ai_voice_extensions");
    m_voiceExtensions->setFocusPolicy(Qt::NoFocus);
    connect(m_voiceExtensions, &QPushButton::clicked, this, &AiChatPanel::extensionsRequested);
    m_voiceExtensions->hide();
    vnl->addWidget(m_voiceExtensions, 0, Qt::AlignLeft);
    m_voiceNotice->hide();
    lay->addWidget(m_voiceNotice);

    auto* inputRow = new QHBoxLayout;
    auto* input = new ChatInput;
    input->submit = [this] {
        if (m_voiceState == VoiceState::Recording) {
            stopVoiceInput();
            return;
        }
        submit();
    };
    m_input = input;
    m_input->setObjectName("ai_input");
    m_input->setPlaceholderText(defaultInputPlaceholder());
    m_micButton = new QToolButton;
    m_micButton->setObjectName("ai_voice");
    m_micButton->setFocusPolicy(Qt::NoFocus);
    m_micButton->setToolButtonStyle(Qt::ToolButtonIconOnly);
    m_micButton->setIconSize(QSize(28, 28));
    m_micButton->setAutoRaise(true);
    m_micButton->setStyleSheet(QString("QToolButton#ai_voice { border: none; padding: 2px; background: transparent; "
                                       "border-radius: 16px; } QToolButton#ai_voice:hover { background: %1; } "
                                       "QToolButton#ai_voice:pressed { background: %2; }")
                                   .arg(Theme::control.name(), Theme::controlLight.name()));
    connect(m_micButton, &QToolButton::clicked, this, &AiChatPanel::toggleVoiceInput);
    m_sendButton = new QToolButton;
    m_sendButton->setObjectName("ai_send");
    m_sendButton->setFocusPolicy(Qt::NoFocus);
    m_sendButton->setToolButtonStyle(Qt::ToolButtonIconOnly);
    m_sendButton->setIconSize(QSize(28, 28));
    m_sendButton->setAutoRaise(true);
    m_sendButton->setStyleSheet(QString("QToolButton#ai_send { border: none; padding: 2px; background: transparent; "
                                        "border-radius: 16px; } QToolButton#ai_send:hover { background: %1; } "
                                        "QToolButton#ai_send:pressed { background: %2; }")
                                    .arg(Theme::control.name(), Theme::controlLight.name()));
    m_sendButton->setIcon(sendIcon(false));
    m_sendButton->setText(T("Senden"));
    m_sendButton->setToolTip(T("Senden (Enter)"));
    connect(m_sendButton, &QToolButton::clicked, this, [this] {
        if (m_chat->busy()) m_chat->stop();
        else submit();
    });
    inputRow->addWidget(m_input, 1);
    inputRow->addWidget(m_micButton, 0, Qt::AlignBottom);
    inputRow->addWidget(m_sendButton, 0, Qt::AlignBottom);
    lay->addLayout(inputRow);

    auto* foot = new QHBoxLayout;
    auto* newChat = new QToolButton;
    newChat->setText(T("Neuer Chat"));
    newChat->setAutoRaise(true);
    connect(newChat, &QToolButton::clicked, this, [this] { m_chat->clear(); });
    auto* copy = new QToolButton;
    copy->setText(T("Kopieren"));
    copy->setAutoRaise(true);
    copy->setToolTip(T("Den ganzen Chat als Text kopieren"));
    connect(copy, &QToolButton::clicked, this, [this] { QApplication::clipboard()->setText(m_chat->transcript()); });
    m_usage = dimLabel();
    m_usage->setObjectName("ai_usage");
    m_usage->setWordWrap(false);
    m_usage->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    foot->addWidget(newChat);
    foot->addWidget(copy);
    foot->addStretch(1);
    foot->addWidget(m_usage);
    lay->addLayout(foot);
    m_pages->addWidget(page);
    m_pages->addWidget(buildSetup());

    m_flush = new QTimer(this);
    m_flush->setSingleShot(true);
    m_flush->setInterval(50);
    connect(m_flush, &QTimer::timeout, this, &AiChatPanel::flush);
    m_tick = new QTimer(this);
    m_tick->setInterval(1000);
    connect(m_tick, &QTimer::timeout, this, &AiChatPanel::updateWorking);
    m_voiceLimit = new QTimer(this);
    m_voiceLimit->setSingleShot(true);
    connect(m_voiceLimit, &QTimer::timeout, this, &AiChatPanel::stopVoiceInput);
    m_voicePulse = new QTimer(this);
    m_voicePulse->setInterval(66); // ~15 Hz pulse / level ring refresh while recording
    connect(m_voicePulse, &QTimer::timeout, this, [this] {
        ++m_voicePulseStep;
        updateVoiceUi();
    });
#ifdef Q_OS_ANDROID
    m_voiceOfferExtensions = false;
#endif
    connect(m_chat, &AiChat::entryAdded, this, &AiChatPanel::addEntry);
    connect(m_chat, &AiChat::entryChanged, this, [this](int i) {
        if (!m_dirty.contains(i)) m_dirty << i;
        if (!m_flush->isActive()) m_flush->start();
    });
    connect(m_chat, &AiChat::cleared, this, &AiChatPanel::rebuild);
    connect(m_chat, &AiChat::busyChanged, this, &AiChatPanel::updateBusy);
    connect(m_chat, &AiChat::usageChanged, this, &AiChatPanel::updateUsage);
    rebuild();
    updateBusy(m_chat->busy());
    updateUsage();
    updateVoiceUi();
}

AiChatPanel::~AiChatPanel()
{
    cancelVoiceInput();
}

// ---------- Chat page ----------

void AiChatPanel::submit()
{
    const QString text = m_input->toPlainText().trimmed();
    if (text.isEmpty() || m_chat->busy() || approvalShown() || m_voiceState != VoiceState::Idle || !m_send) return;
    clearVoiceMessage();
    m_follow = true;
    if (m_send(text)) m_input->clear();
}

void AiChatPanel::sendText(const QString& text)
{
    m_input->setPlainText(text);
    submit();
}

// ---------- Voice input ----------

QString AiChatPanel::voiceLanguage() const
{
    return AiChatVoice::normalizeLanguage(I18n::installedLanguage());
}

QString AiChatPanel::voiceMessage() const
{
    return m_voiceNotice && !m_voiceNotice->isHidden() ? m_voiceMessage->text() : QString();
}

void AiChatPanel::clearVoiceMessage()
{
    if (!m_voiceNotice) return;
    m_voiceMessage->clear();
    m_voiceExtensions->hide();
    m_voiceNotice->hide();
}

void AiChatPanel::showVoiceMessage(const QString& text, bool offerExtensions)
{
    if (!m_voiceNotice) return;
    m_voiceMessage->setText(text);
    m_voiceExtensions->setVisible(offerExtensions && m_voiceOfferExtensions);
    m_voiceNotice->setVisible(!text.isEmpty());
}

void AiChatPanel::cleanupVoiceFile()
{
    if (!m_voiceWavPath.isEmpty()) {
        QFile::remove(m_voiceWavPath);
        m_voiceWavPath.clear();
    }
}

void AiChatPanel::toggleVoiceInput()
{
    if (setupShown() || approvalShown()) return;
    if (m_voiceState == VoiceState::Recording) {
        stopVoiceInput();
    } else if (m_voiceState == VoiceState::Idle) {
        startVoiceInput();
    }
}

void AiChatPanel::startVoiceInput()
{
    if (m_voiceState != VoiceState::Idle || setupShown() || approvalShown()) return;
    clearVoiceMessage();
    const QString lang = voiceLanguage();
    QString missing;
    if (!m_voiceTranscriber.available || !m_voiceTranscriber.transcribe || !m_voiceTranscriber.available(lang, &missing)) {
        showVoiceMessage(missing.isEmpty()
                             ? T("Dafür wird die Erweiterung „Whisper“ mit einem Sprachmodell gebraucht (einmaliger Download).")
                             : missing,
                         true);
        return;
    }
    if (!m_voiceRecorder.start || !m_voiceRecorder.stop) {
        showVoiceMessage(T("Kein Eingabegerät verfügbar."));
        return;
    }
    const QString tempDir = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
    if (tempDir.isEmpty() || !QDir().mkpath(tempDir)) {
        showVoiceMessage(T("Kein Eingabegerät verfügbar."));
        return;
    }
    m_voiceWavPath = QDir(tempDir).filePath(
        QString("schneidi-chat-voice-%1.wav").arg(QUuid::createUuid().toString(QUuid::Id128).left(12)));
    m_voiceLanguage = lang;
    m_voiceState = VoiceState::Recording;
    m_voiceLevel = 0.f;
    m_voicePulseStep = 0;
    const int serial = ++m_voiceSerial;
    m_voiceLimit->start(m_voiceMaxMs);
    m_voicePulse->start();
    updateVoiceUi();
    m_input->setFocus();

    QPointer<AiChatPanel> self(this);
    m_voiceRecorder.start(
        m_voiceWavPath,
        [self, serial] {
            if (!self) return;
            if (serial != self->m_voiceSerial || self->m_voiceState != VoiceState::Recording) {
                if (self->m_voiceRecorder.cancel) self->m_voiceRecorder.cancel();
                return;
            }
            // Restart the limit timer once audio capture actually started
            self->m_voiceLimit->start(self->m_voiceMaxMs);
        },
        [self, serial](float level) {
            if (!self || serial != self->m_voiceSerial || self->m_voiceState != VoiceState::Recording) return;
            self->m_voiceLevel = std::clamp(level, 0.f, 1.f);
        },
        [self, serial](const QString& error) {
            if (!self || serial != self->m_voiceSerial || self->m_voiceState != VoiceState::Recording) return;
            self->m_voiceLimit->stop();
            self->m_voicePulse->stop();
            self->cleanupVoiceFile();
            self->m_voiceState = VoiceState::Idle;
            self->m_voiceLevel = 0.f;
            self->updateVoiceUi();
            self->showVoiceMessage(error.isEmpty() ? T("Kein Eingabegerät verfügbar.") : error);
            self->m_input->setFocus();
        });
}

void AiChatPanel::stopVoiceInput()
{
    if (m_voiceState != VoiceState::Recording) return;
    m_voiceLimit->stop();
    m_voicePulse->stop();
    m_voiceLevel = 0.f;
    m_voiceState = VoiceState::Transcribing;
    const int serial = m_voiceSerial;
    const QString wavPath = m_voiceWavPath;
    const QString lang = m_voiceLanguage;
    m_input->setPlaceholderText(T("Wird erkannt …"));
    updateVoiceUi();
    m_input->setFocus();

    QPointer<AiChatPanel> self(this);
    m_voiceRecorder.stop([self, serial, wavPath, lang](bool ok, const QString& error) {
        if (!self || serial != self->m_voiceSerial || self->m_voiceState != VoiceState::Transcribing) {
            if (!wavPath.isEmpty()) QFile::remove(wavPath);
            return;
        }
        if (!ok) {
            self->cleanupVoiceFile();
            self->m_voiceState = VoiceState::Idle;
            self->m_input->setPlaceholderText(defaultInputPlaceholder());
            self->updateVoiceUi();
            self->showVoiceMessage(error.isEmpty() ? T("Nichts aufgenommen.") : error);
            self->m_input->setFocus();
            return;
        }
        self->m_voiceTranscriber.transcribe(
            wavPath, lang, [self, serial](bool ok, const QString& text, const QString& error) {
                if (!self || serial != self->m_voiceSerial || self->m_voiceState != VoiceState::Transcribing) return;
                self->cleanupVoiceFile();
                self->m_voiceState = VoiceState::Idle;
                self->m_input->setPlaceholderText(defaultInputPlaceholder());
                self->updateVoiceUi();
                if (!ok) {
                    self->showVoiceMessage(error.isEmpty() ? T("Spracherkennung fehlgeschlagen.") : error);
                    self->m_input->setFocus();
                    return;
                }
                const QString trimmed = text.trimmed();
                if (trimmed.isEmpty()) {
                    self->showVoiceMessage(T("Keine Sprache erkannt."));
                } else {
                    self->clearVoiceMessage();
                    self->insertVoiceText(trimmed);
                }
                self->m_input->setFocus();
            });
    });
}

void AiChatPanel::cancelVoiceInput()
{
    if (m_voiceState == VoiceState::Idle) return;
    const VoiceState prev = m_voiceState;
    ++m_voiceSerial;
    m_voiceLimit->stop();
    m_voicePulse->stop();
    m_voiceState = VoiceState::Idle;
    m_voiceLevel = 0.f;
    if (prev == VoiceState::Recording && m_voiceRecorder.cancel) m_voiceRecorder.cancel();
    if (prev == VoiceState::Transcribing) {
        if (m_voiceRecorder.cancel) m_voiceRecorder.cancel();
        if (m_voiceTranscriber.cancel) m_voiceTranscriber.cancel();
    }
    cleanupVoiceFile();
    m_input->setPlaceholderText(defaultInputPlaceholder());
    clearVoiceMessage();
    updateVoiceUi();
    if (m_input->isEnabled()) m_input->setFocus();
}

void AiChatPanel::insertVoiceText(const QString& text)
{
    const QString doc = m_input->toPlainText();
    QTextCursor c = m_input->textCursor();
    const int selStart = std::min(c.anchor(), c.position());
    const int selEnd = std::max(c.anchor(), c.position());
    QString out = text;
    if (selStart > 0 && selStart <= doc.size()) {
        const QChar before = doc.at(selStart - 1);
        if (!before.isSpace() && !QStringLiteral("([{\"'„/").contains(before)) out.prepend(QLatin1Char(' '));
    }
    if (selEnd >= 0 && selEnd < doc.size()) {
        const QChar after = doc.at(selEnd);
        if (!after.isSpace() && !QStringLiteral(".,;:!?)]}\"'“").contains(after)) out.append(QLatin1Char(' '));
    }
    c.insertText(out);
    m_input->setTextCursor(c);
    m_input->ensureCursorVisible();
}

void AiChatPanel::updateVoiceUi()
{
    if (!m_micButton) return;
    const float pulse = 0.5f + 0.5f * std::sin(m_voicePulseStep * 0.42f);
    // Boost quiet speech levels gently so normal voice visibly moves the level ring
    const float level = std::sqrt(std::clamp(m_voiceLevel, 0.f, 1.f));
    m_micButton->setIcon(micIcon(m_voiceState, pulse, level));
    switch (m_voiceState) {
    case VoiceState::Idle:
        m_micButton->setEnabled(!approvalShown());
        m_micButton->setText(T("Spracheingabe"));
        m_micButton->setToolTip(T("Spracheingabe"));
        break;
    case VoiceState::Recording:
        m_micButton->setEnabled(!approvalShown());
        m_micButton->setText(T("Aufnahme beenden"));
        m_micButton->setToolTip(T("Aufnahme läuft – klicken zum Beenden"));
        break;
    case VoiceState::Transcribing:
        m_micButton->setEnabled(false);
        m_micButton->setText(T("Wird erkannt …"));
        m_micButton->setToolTip(T("Wird erkannt …"));
        break;
    }
}

void AiChatPanel::addEntry(int index)
{
    flush();
    const Entry& e = m_chat->entries().value(index);
    EntryWidget* view = nullptr;
    if (e.kind == Entry::Kind::Plan) {
        auto* card = new PlanCard;
        card->run = [this](const QString& id, const QVector<int>& steps) { emit planRun(id, steps); };
        card->discard = [this](const QString& id) { emit planDiscarded(id); };
        card->setBusy(m_chat->busy());
        view = card;
    } else if (e.kind == Entry::Kind::Change) {
        auto* line = new ChangeLine;
        line->undo = [this](int token) {
            if (token == AiChat::kSuggestion) emit memoryRequested();
            else emit changeUndoRequested(token);
        };
        view = line;
    } else {
        view = new EntryView(e.kind);
    }
    view->set(e);
    m_listLayout->insertWidget(m_listLayout->indexOf(m_working), view); // above the working line and the stretch
    m_widgets << view;
    updateEmpty();
    updateWorking();
    if (e.kind == Entry::Kind::User) scrollDown(true);
}

void AiChatPanel::updateEntry(int index)
{
    if (index < 0 || index >= m_widgets.size() || index >= m_chat->entries().size()) return;
    static_cast<EntryWidget*>(m_widgets[index])->set(m_chat->entries()[index]);
}

void AiChatPanel::flush()
{
    const QVector<int> dirty = m_dirty;
    m_dirty.clear();
    for (int i : dirty) updateEntry(i);
    if (!dirty.isEmpty()) updateWorking();
}

void AiChatPanel::updateWorking()
{
    // Thinking, waiting for the provider, starting the tools: nothing in the list moves meanwhile
    bool shown = m_chat->busy();
    if (shown && !m_chat->entries().isEmpty()) {
        const Entry& last = m_chat->entries().last();
        shown = last.state != Entry::State::Running; // a running tool or streaming text shows it itself
    }
    m_working->setVisible(shown);
    // The model is silent: for how long; a local one may first read ~15,000 tokens for minutes on a weak computer
    QString text = T("Die KI arbeitet …");
    const qint64 ms = m_chat->waitingMs();
    if (ms >= 5000) text += QString(" %1 s").arg(ms / 1000);
    if (ms >= m_slowHintMs && m_chat->localModel())
        text += "\n" + T("Ein Modell auf diesem Rechner liest zuerst die ganze Anfrage (etwa %1 Token, mit den Werkzeugen "
                         "und der Anleitung) – auf schwacher Hardware dauert das Minuten.")
                           .arg(m_chat->requestTokens());
    m_working->setText(text);
}

QString AiChatPanel::workingText() const { return m_working->isVisible() ? m_working->text() : QString(); }

void AiChatPanel::rebuild()
{
    m_dirty.clear();
    qDeleteAll(m_widgets);
    m_widgets.clear();
    for (int i = 0; i < m_chat->entries().size(); ++i) addEntry(i);
    updateEmpty();
    updateUsage();
}

void AiChatPanel::updateEmpty() { m_empty->setVisible(m_widgets.isEmpty()); }

void AiChatPanel::scrollDown(bool force)
{
    if (force) m_follow = true;
    QScrollBar* bar = m_scroll->verticalScrollBar();
    if (m_follow) bar->setValue(bar->maximum());
}

namespace {

// The round send/stop button's picture, drawn (no icon files): an arrow up on the primary colour, while the AI works a
// filled square on red (the colleague missed the old stop button, 26.11.; the round icon button: the user, 30.11.)
QPixmap sendPixmap(bool stop, qreal dpr)
{
    constexpr int kSize = 28;
    QPixmap pm(QSize(kSize, kSize) * dpr);
    pm.setDevicePixelRatio(dpr);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    p.setBrush(stop ? Theme::warning : Theme::primary);
    p.drawEllipse(QRectF(0.5, 0.5, kSize - 1, kSize - 1));
    if (stop) {
        p.setBrush(Qt::white);
        p.drawRoundedRect(QRectF(9, 9, 10, 10), 2, 2);
    } else {
        QPen pen(Theme::onPrimary, 2.4, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        p.setPen(pen);
        p.setBrush(Qt::NoBrush);
        p.drawLine(QPointF(14, 20), QPointF(14, 8.5));
        QPainterPath head;
        head.moveTo(8.5, 13.5);
        head.lineTo(14, 8);
        head.lineTo(19.5, 13.5);
        p.drawPath(head);
    }
    p.end();
    return pm;
}

QIcon sendIcon(bool stop)
{
    QIcon icon; // sharp at every screen scale (the panel may move to another screen)
    for (qreal dpr : {1.0, 1.5, 2.0, 3.0}) icon.addPixmap(sendPixmap(stop, dpr));
    return icon;
}

// Round microphone button matching sendPixmap's size and style: grey circle + mic glyph when idle, red with a pulsing
// dot and audio-level ring while recording, three dots while whisper transcribes.
QPixmap micPixmap(AiChatPanel::VoiceState state, float pulse, float level, qreal dpr)
{
    constexpr int kSize = 28;
    QPixmap pm(QSize(kSize, kSize) * dpr);
    pm.setDevicePixelRatio(dpr);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);

    const auto drawMic = [&](const QColor& fg, qreal scale) {
        p.save();
        p.translate(14.0, 14.0);
        p.scale(scale, scale);
        p.translate(-14.0, -14.0);
        p.setPen(Qt::NoPen);
        p.setBrush(fg);
        p.drawRoundedRect(QRectF(11.3, 6.8, 5.4, 8.6), 2.7, 2.7);
        QPen pen(fg, 1.7, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        p.setPen(pen);
        p.setBrush(Qt::NoBrush);
        p.drawArc(QRectF(8.7, 8.2, 10.6, 9.8), 180 * 16, 180 * 16);
        p.drawLine(QPointF(14.0, 18.0), QPointF(14.0, 20.8));
        p.drawLine(QPointF(11.2, 20.8), QPointF(16.8, 20.8));
        p.restore();
    };

    if (state == AiChatPanel::VoiceState::Recording) {
        const float ring = std::clamp(std::max(0.25f + 0.55f * pulse, level), 0.f, 1.f);
        // Outer level/pulse ring
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(Theme::alpha(Theme::recording, int(70 + 185 * ring)), 1.5 + 1.0 * ring));
        const qreal inset = 1.6 - 0.5 * ring;
        p.drawEllipse(QRectF(inset, inset, kSize - 2 * inset, kSize - 2 * inset));
        // Solid red circle + white microphone
        p.setPen(Qt::NoPen);
        p.setBrush(Theme::recording);
        p.drawEllipse(QRectF(3.2, 3.2, kSize - 6.4, kSize - 6.4));
        drawMic(Qt::white, 0.85);
        // Pulsing dot at top-right
        p.setPen(Qt::NoPen);
        p.setBrush(Theme::alpha(Qt::white, int(110 + 145 * pulse)));
        p.drawEllipse(QPointF(22.2, 5.8), 2.0, 2.0);
    } else if (state == AiChatPanel::VoiceState::Transcribing) {
        p.setPen(Qt::NoPen);
        p.setBrush(Theme::control);
        p.drawEllipse(QRectF(0.5, 0.5, kSize - 1, kSize - 1));
        p.setBrush(Theme::textDim);
        for (qreal x : {9.5, 14.0, 18.5}) p.drawEllipse(QPointF(x, 14.0), 1.6, 1.6);
    } else {
        p.setPen(Qt::NoPen);
        p.setBrush(Theme::control);
        p.drawEllipse(QRectF(0.5, 0.5, kSize - 1, kSize - 1));
        drawMic(Theme::text, 1.0);
    }
    p.end();
    return pm;
}

QIcon micIcon(AiChatPanel::VoiceState state, float pulse, float level)
{
    QIcon icon;
    for (qreal dpr : {1.0, 1.5, 2.0, 3.0}) icon.addPixmap(micPixmap(state, pulse, level, dpr));
    return icon;
}

} // namespace

void AiChatPanel::updateBusy(bool busy)
{
    if (busy) m_tick->start();
    else m_tick->stop();
    for (QWidget* w : std::as_const(m_widgets)) // a plan runs only while the AI is not working
        if (auto* card = dynamic_cast<PlanCard*>(w)) card->setBusy(busy);
    updateWorking();
    // Working: a red round stop button that cannot be missed (the colleague's test 26.11.: the AI "just works on",
    // the send button turned "Stopp" was not seen); the text stays for screen readers and the tooltip
    m_sendButton->setText(busy ? T("Stopp") : T("Senden"));
    m_sendButton->setToolTip(busy ? T("Die KI anhalten (Esc)") : T("Senden (Enter)"));
    m_sendButton->setIcon(sendIcon(busy));
}

bool AiChatPanel::event(QEvent* e)
{
    // Window shortcuts on Escape (drawing, large viewer, voice-over) would take it first: while voice input is active
    // or the AI works, Escape belongs to the chat (the key reaches the panel from its focused child: input, list)
    if (e->type() == QEvent::ShortcutOverride && (m_chat->busy() || voiceBusy())) {
        auto* k = static_cast<QKeyEvent*>(e);
        if (k->key() == Qt::Key_Escape && k->modifiers() == Qt::NoModifier) {
            e->accept();
            return true;
        }
    }
    return QWidget::event(e);
}

void AiChatPanel::keyPressEvent(QKeyEvent* e)
{
    if (e->key() == Qt::Key_Escape && e->modifiers() == Qt::NoModifier) {
        if (voiceBusy()) {
            cancelVoiceInput();
            e->accept();
            return;
        }
        if (m_chat->busy()) {
            m_chat->stop();
            e->accept();
            return;
        }
    }
    if ((e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) && !(e->modifiers() & Qt::ShiftModifier)
        && m_voiceState == VoiceState::Recording) {
        stopVoiceInput();
        e->accept();
        return;
    }
    QWidget::keyPressEvent(e);
}

void AiChatPanel::updateUsage()
{
    const Ai::Usage u = m_chat->usage();
    // An own model: how full its context is (the last request), not a sum nobody pays for
    if (m_chat->ownModel()) {
        const qint64 last = m_chat->lastInput(), context = m_chat->currentContext();
        m_usage->setText(!last ? QString() : context > 0 ? T("%1 von %2 Token").arg(tokens(last), tokens(context))
                                                         : T("%1 Token").arg(tokens(last)));
        m_usage->setToolTip(T("Größe der letzten Anfrage (so viel liest das Modell bei jedem Schritt, mit dem ganzen "
                              "Chat) und die Kontextlänge des Modells. Ein Modell auf deinem Rechner kostet nichts; "
                              "„Neuer Chat“ fängt wieder klein an."));
        return;
    }
    m_usage->setText(u.input || u.output ? T("%1 Token").arg(tokens(u.input + u.output)) : QString());
    m_usage->setToolTip(T("Token dieses Chats (danach rechnet der Anbieter ab): %1 gesendet, davon %2 aus seinem "
                          "Zwischenspeicher (günstiger), %3 erhalten")
                            .arg(tokens(u.input), tokens(u.cached), tokens(u.output)));
}

void AiChatPanel::setProviderText(const QString& text, const QString& tip)
{
    m_providerText = text;
    m_provider->setToolTip(tip);
    elideProvider();
}

void AiChatPanel::elideProvider()
{
    m_provider->setText(
        m_provider->fontMetrics().elidedText(m_providerText, Qt::ElideMiddle, std::max(40, m_provider->width())));
}

void AiChatPanel::resizeEvent(QResizeEvent* e)
{
    QWidget::resizeEvent(e);
    elideProvider();
}

void AiChatPanel::setDockedLeft(bool left)
{
    m_left->setChecked(left);
    m_right->setChecked(!left);
}

void AiChatPanel::setAdaptEnabled(bool on)
{
    if (!m_adapt) return;
    const QSignalBlocker blocker(m_adapt);
    m_adapt->setChecked(on);
}

void AiChatPanel::showApproval(const QString& text)
{
    cancelVoiceInput();
    m_approvalText->setText(text);
    m_approval->show();
    m_input->setEnabled(false);
    m_sendButton->setEnabled(false);
    updateVoiceUi();
}

void AiChatPanel::hideApproval()
{
    m_approval->hide();
    m_input->setEnabled(true);
    m_sendButton->setEnabled(true);
    updateVoiceUi();
}

bool AiChatPanel::approvalShown() const { return !m_approval->isHidden(); }

// ---------- Setup page ----------

QWidget* AiChatPanel::buildSetup()
{
    auto* page = new QWidget;
    page->setObjectName("ai_setup");
    auto* lay = new QVBoxLayout(page);
    lay->setContentsMargins(10, 10, 10, 10);
    lay->setSpacing(8);
    auto* title = m_setupTitle = new QLabel(T("KI-Chat einrichten"));
    title->setStyleSheet("font-weight: 600;");
    lay->addWidget(title);
    m_setupText = dimLabel(T("Die KI bearbeitet dein offenes Projekt: schneiden, Pausen entfernen, Titel, Ton, Farbe … "
                             "Jede Änderung kannst du rückgängig machen. Wähle, mit welcher KI du arbeiten willst."));
    lay->addWidget(m_setupText);
    // A phone (setCompact): first only a button; the form after it (or a note when this build cannot connect)
    m_setupIntro = new QWidget;
    m_setupIntro->setObjectName("ai_setup_intro");
    auto* introLay = new QVBoxLayout(m_setupIntro);
    introLay->setContentsMargins(0, 4, 0, 0);
    m_setupOpen = new QPushButton(T("KI einrichten"));
    m_setupOpen->setObjectName("ai_setup_open");
    m_setupOpen->setStyleSheet(Theme::primaryButtonStyle());
    introLay->addWidget(m_setupOpen);
    auto* noTls = dimLabel(T("Auf diesem Gerät geht der KI-Chat noch nicht: dieser App fehlt die verschlüsselte "
                             "Verbindung zu den KI-Anbietern. Alles andere geht ohne KI."));
    noTls->setObjectName("ai_setup_no_tls");
    introLay->addWidget(noTls);
    m_setupIntro->hide();
    lay->addWidget(m_setupIntro);
    m_setupBody = new QWidget;
    auto* bodyLay = new QVBoxLayout(m_setupBody);
    bodyLay->setContentsMargins(0, 0, 0, 0);
    bodyLay->setSpacing(8);
    lay->addWidget(m_setupBody);
    connect(m_setupOpen, &QPushButton::clicked, this, [this] {
        m_setupIntro->hide();
        m_setupBody->show();
    });
    auto* form = new QFormLayout;
    form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
    form->setRowWrapPolicy(QFormLayout::WrapAllRows); // labels above the fields: the panel is narrow
    m_setupProvider = new QComboBox;
    m_setupProvider->setObjectName("ai_setup_provider");
    for (const Ai::Preset& p : Ai::presets()) m_setupProvider->addItem(T(p.name), p.id);
    form->addRow(T("Anbieter"), m_setupProvider);
    m_setupAddress = new QLineEdit;
    m_setupAddress->setObjectName("ai_setup_address");
    m_setupAddress->setPlaceholderText("http://server:8000/v1");
    form->addRow(T("Adresse"), m_setupAddress);
    m_setupForm = form;
    m_setupKey = new QLineEdit;
    m_setupKey->setObjectName("ai_setup_key");
    m_setupKey->setEchoMode(QLineEdit::Password);
    form->addRow(T("Schlüssel"), m_setupKey);
    m_setupKeyHint = dimLabel();
    form->addRow(m_setupKeyHint);
    m_setupModel = new QComboBox;
    m_setupModel->setObjectName("ai_setup_model");
    m_setupModel->setEditable(true);
    m_setupModel->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    form->addRow(T("Modell"), m_setupModel);
    bodyLay->addLayout(form);
    auto* start = new QPushButton(T("Chat starten"));
    start->setObjectName("ai_setup_start");
    start->setDefault(true);
    connect(start, &QPushButton::clicked, this, [this] {
        const QString provider = m_setupProvider->currentData().toString();
        const Ai::Preset* p = Ai::preset(provider);
        const QString key = m_setupKey->text().trimmed();
        const bool keyElsewhere = m_keyHint && !m_keyHint(provider).isEmpty();
        if (p && p->needsKey && key.isEmpty() && !keyElsewhere) {
            m_setupMessage->setText(T("Bitte den API-Schlüssel eingeben."));
            m_setupKey->setFocus();
            return;
        }
        if (provider == "custom" && m_setupAddress->text().trimmed().isEmpty()) {
            m_setupMessage->setText(T("Bitte die Adresse des Servers angeben."));
            m_setupAddress->setFocus();
            return;
        }
        if (m_setupModel->currentText().trimmed().isEmpty()) {
            m_setupMessage->setText(T("Bitte ein Modell angeben."));
            return;
        }
        m_setupMessage->clear();
        emit setupDone({provider, key, m_setupModel->currentText().trimmed(),
                        provider == "custom" ? m_setupAddress->text().trimmed() : QString()});
        m_setupKey->clear();
    });
    auto* row = new QHBoxLayout;
    row->addWidget(start);
    row->addStretch(1);
    bodyLay->addLayout(row);
    m_setupMessage = new QLabel;
    m_setupMessage->setWordWrap(true);
    m_setupMessage->setStyleSheet(QString("color: %1;").arg(Theme::warning.name()));
    bodyLay->addWidget(m_setupMessage);
    auto* more = new QLabel(QString("<a href=\"settings\">%1</a>").arg(T("Mehr in Einstellungen › KI …").toHtmlEscaped()));
    more->setTextInteractionFlags(Qt::LinksAccessibleByMouse | Qt::LinksAccessibleByKeyboard);
    connect(more, &QLabel::linkActivated, this, &AiChatPanel::settingsRequested);
    lay->addWidget(more);
    lay->addWidget(dimLabel(T("Ollama läuft ohne Schlüssel auf deinem Rechner. Andere Adressen (eigener Server, Firma) "
                              "stellst du in den Einstellungen ein.")));
    lay->addStretch(1);
    connect(m_setupProvider, &QComboBox::currentIndexChanged, this, &AiChatPanel::setupProviderChanged);
    setupProviderChanged();
    return page;
}

void AiChatPanel::setupProviderChanged()
{
    const QString id = m_setupProvider->currentData().toString();
    const Ai::Preset* p = Ai::preset(id);
    m_setupModel->clear();
    if (p && !p->model.isEmpty()) m_setupModel->addItem(p->model);
    m_setupModel->setCurrentText(p ? p->model : QString());
    m_setupForm->setRowVisible(m_setupAddress, id == "custom");
    const QString hint = m_keyHint ? m_keyHint(id) : QString();
    m_setupKey->setEnabled(!p || p->needsKey || !hint.isEmpty() || id == "custom");
    m_setupKey->setPlaceholderText(hint.isEmpty() ? (p && !p->needsKey ? T("nicht nötig") : QString()) : T("schon vorhanden"));
    if (!hint.isEmpty()) m_setupKeyHint->setText(hint);
    else if (p && !p->needsKey) m_setupKeyHint->setText(T("Kein Schlüssel nötig."));
    else
        m_setupKeyHint->setText(T("Den API-Schlüssel bekommst du auf der Website des Anbieters. Oder setze die "
                                  "Umgebungsvariable %1.")
                                    .arg(p && !p->keyEnv.isEmpty() ? p->keyEnv : QString("SCHNEIDI_AI_KEY")));
}

bool AiChatPanel::canConnect()
{
    if (qEnvironmentVariableIntValue("SCHNEIDI_AI_NO_TLS") == 1) return false;
    return QSslSocket::supportsSsl();
}

void AiChatPanel::setCompact(bool on)
{
    m_compact = on;
    if (m_headerTitle) m_headerTitle->setVisible(!on);
    if (m_left) m_left->setVisible(!on);
    if (m_right) m_right->setVisible(!on);
    // (the touch style's menu arrow stood alone under the "⋯")
    m_menuButton->setStyleSheet(on ? QStringLiteral("QToolButton::menu-indicator { image: none; width: 0px; }") : QString());
    const bool tls = canConnect();
    m_setupIntro->setVisible(on);
    m_setupOpen->setVisible(tls);
    if (auto* note = m_setupIntro->findChild<QLabel*>("ai_setup_no_tls")) note->setVisible(!tls);
    m_setupBody->setVisible(!on);
    if (m_setupTitle) m_setupTitle->setText(on ? T("Mit der KI schneiden") : T("KI-Chat einrichten"));
    // (no choice in sight on the phone's first view: the text without "choose which AI")
    m_setupText->setText(on ? T("Die KI bearbeitet dein offenes Projekt: schneiden, Pausen entfernen, Titel, Ton, "
                                "Farbe … Jede Änderung kannst du rückgängig machen.")
                            : T("Die KI bearbeitet dein offenes Projekt: schneiden, Pausen entfernen, Titel, Ton, Farbe … "
                                "Jede Änderung kannst du rückgängig machen. Wähle, mit welcher KI du arbeiten willst."));
    updateCompactHeader();
}

void AiChatPanel::updateCompactHeader()
{
    // The phone's sheet has its title; while the setup shows, the chat's header row (model, menu) is an empty bar
    if (m_header) m_header->setVisible(!(m_compact && setupShown()));
}

void AiChatPanel::showSetup(bool on, const QString& provider, const QString& message)
{
    if (on) {
        cancelVoiceInput();
        if (const int i = m_setupProvider->findData(provider); i >= 0) m_setupProvider->setCurrentIndex(i);
        setupProviderChanged();
        m_setupMessage->setText(message);
        if (m_compact && !message.isEmpty() && canConnect()) { // (a message about the form: the form in sight)
            m_setupIntro->hide();
            m_setupBody->show();
        }
    }
    m_pages->setCurrentIndex(on ? 1 : 0);
    updateCompactHeader();
}

bool AiChatPanel::setupShown() const { return m_pages->currentIndex() == 1; }
