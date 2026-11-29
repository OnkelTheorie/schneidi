// SPDX-License-Identifier: AGPL-3.0-only
#include "app/CommandPalette.h"

#include "app/Theme.h"
#include "core/I18n.h"

#include <QApplication>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QPainter>
#include <QStandardItemModel>
#include <QStyledItemDelegate>
#include <QVBoxLayout>

namespace {

enum Role { IdRole = Qt::UserRole + 1, WhereRole, ValueRole, KeyRole, KindRole, EnabledRole, OnRole };

// One result row: tick (switches), name, value (settings) - menu/page dim on the right, the key in a cap
class RowDelegate : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex&) const override
    {
        return {option.rect.width(), option.fontMetrics.height() + 12};
    }

    void paint(QPainter* p, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        p->save();
        const QRect r = option.rect;
        const bool selected = option.state & QStyle::State_Selected;
        if (selected) p->fillRect(r, Theme::mix(Theme::panel, Theme::primary, 0.35));
        else if (option.state & QStyle::State_MouseOver) p->fillRect(r, Theme::control);
        const bool enabled = index.data(EnabledRole).toBool();
        const QFontMetrics fm = option.fontMetrics;
        int x = r.left() + 8;
        const int right = r.right() - 8;
        // Tick column: on = ✓, off = an empty box (only switches)
        const int tick = fm.height();
        if (index.data(KindRole).toInt() == int(CommandIndex::Kind::Toggle)) {
            const QRect box(x, r.center().y() - tick / 2 + 1, tick - 2, tick - 2);
            p->setPen(enabled ? Theme::textDim : Theme::textFaint);
            p->drawRoundedRect(box, 2, 2);
            if (index.data(OnRole).toBool()) {
                p->setPen(QPen(Theme::primary, 2));
                p->drawText(box, Qt::AlignCenter, QStringLiteral("✓"));
            }
        }
        x += tick + 4;
        // The key, right
        int end = right;
        const QString key = index.data(KeyRole).toString();
        if (!key.isEmpty()) {
            const int w = fm.horizontalAdvance(key) + 10;
            const QRect cap(end - w, r.top() + 4, w, r.height() - 8);
            p->setPen(Theme::border);
            p->setBrush(Theme::control);
            p->drawRoundedRect(cap, 3, 3);
            p->setPen(Theme::text);
            p->drawText(cap, Qt::AlignCenter, key);
            end = cap.left() - 8;
        }
        // Name and value, then the menu/page with what room is left
        const QString name = index.data(Qt::DisplayRole).toString();
        const QString value = index.data(ValueRole).toString();
        const QString where = index.data(WhereRole).toString();
        const int whereRoom = std::min(fm.horizontalAdvance(where), (end - x) * 2 / 5);
        const int nameRoom = end - x - (whereRoom > 0 ? whereRoom + 12 : 0);
        const QString shownName = fm.elidedText(name, Qt::ElideRight, nameRoom);
        p->setPen(enabled ? Theme::text : Theme::textFaint);
        p->drawText(QRect(x, r.top(), nameRoom, r.height()), Qt::AlignVCenter | Qt::AlignLeft, shownName);
        int after = x + fm.horizontalAdvance(shownName);
        if (!value.isEmpty() && shownName == name) {
            const QString v = fm.elidedText("  " + value, Qt::ElideRight, x + nameRoom - after);
            p->setPen(enabled ? Theme::primary : Theme::textFaint);
            p->drawText(QRect(after, r.top(), x + nameRoom - after, r.height()), Qt::AlignVCenter | Qt::AlignLeft, v);
        }
        if (whereRoom > 0) {
            p->setPen(Theme::textDim);
            p->drawText(QRect(end - whereRoom, r.top(), whereRoom, r.height()), Qt::AlignVCenter | Qt::AlignRight,
                        fm.elidedText(where, Qt::ElideLeft, whereRoom));
        }
        p->restore();
    }
};

} // namespace

CommandPalette::CommandPalette(QWidget* window) : QFrame(window)
{
    setObjectName("command_palette");
    setFrameShape(QFrame::StyledPanel);
    setAttribute(Qt::WA_StyledBackground);
    setStyleSheet(QString("#command_palette { background: %1; border: 1px solid %2; border-radius: 6px; }")
                      .arg(Theme::panelHeader.name(), Theme::mix(Theme::border, Theme::primary, 0.4).name()));
    auto* lay = new QVBoxLayout(this);
    lay->setContentsMargins(8, 8, 8, 8);
    lay->setSpacing(6);
    m_field = new QLineEdit;
    m_field->setObjectName("command_palette_field");
    m_field->setPlaceholderText(T("Befehl oder Einstellung suchen…"));
    m_field->setClearButtonEnabled(true);
    lay->addWidget(m_field);
    m_model = new QStandardItemModel(this);
    m_list = new QListView;
    m_list->setObjectName("command_palette_list");
    m_list->setModel(m_model);
    m_list->setItemDelegate(new RowDelegate(m_list));
    m_list->setUniformItemSizes(true);
    m_list->setMouseTracking(true);
    m_list->setFocusPolicy(Qt::NoFocus); // the keys stay in the field
    m_list->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_list->setFrameShape(QFrame::NoFrame);
    m_list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_list->setStyleSheet(QString("QListView { background: %1; }").arg(Theme::panelHeader.name()));
    lay->addWidget(m_list, 1);
    m_hint = new QLabel;
    m_hint->setObjectName("command_palette_hint");
    m_hint->setWordWrap(true);
    m_hint->setStyleSheet(QString("color: %1; padding: 4px;").arg(Theme::textDim.name()));
    lay->addWidget(m_hint);
    connect(m_field, &QLineEdit::textChanged, this, &CommandPalette::refresh);
    connect(m_list, &QListView::clicked, this, [this](const QModelIndex& i) {
        m_list->setCurrentIndex(i);
        choose();
    });
    m_field->installEventFilter(this);
    window->installEventFilter(this); // follows the window's size
    connect(qApp, &QApplication::focusChanged, this, [this](QWidget*, QWidget* now) {
        if (isVisible() && now && now != this && !isAncestorOf(now)) dismiss();
    });
    hide();
}

void CommandPalette::setEntries(const QVector<CommandIndex::Entry>& entries)
{
    const QString current = currentId();
    m_entries = entries;
    refresh();
    for (int row = 0; row < m_model->rowCount(); ++row)
        if (m_model->item(row)->data(IdRole).toString() == current) m_list->setCurrentIndex(m_model->index(row, 0));
}

void CommandPalette::popup()
{
    m_field->clear();
    refresh();
    place();
    show();
    raise();
    m_field->setFocus(Qt::ShortcutFocusReason);
}

void CommandPalette::dismiss()
{
    if (!isVisible()) return;
    hide();
    if (auto* w = parentWidget()) w->setFocus(Qt::OtherFocusReason);
}

void CommandPalette::place()
{
    QWidget* w = parentWidget();
    const int width = std::min(680, std::max(280, w->width() - 32));
    const int rows = std::min(12, std::max(1, m_model->rowCount()));
    const int rowHeight = fontMetrics().height() + 12;
    const int listHeight = m_model->rowCount() ? rows * rowHeight + 4 : 0;
    m_list->setVisible(listHeight > 0);
    m_list->setFixedHeight(listHeight);
    adjustSize();
    const int height = std::min(sizeHint().height(), std::max(120, w->height() - 80));
    setGeometry((w->width() - width) / 2, std::min(64, w->height() / 8), width, height);
}

void CommandPalette::refresh()
{
    m_model->clear();
    const QString query = m_field->text().trimmed();
    QVector<int> rows;
    if (query.isEmpty()) {
        for (const QString& id : std::as_const(m_recent))
            if (const int i = CommandIndex::find(m_entries, id); i >= 0) rows << i;
    } else {
        for (const CommandIndex::Hit& h : CommandIndex::search(m_entries, query, kMaxResults)) rows << h.index;
    }
    for (int i : rows) {
        const CommandIndex::Entry& e = m_entries[i];
        auto* item = new QStandardItem(e.name);
        item->setData(e.id, IdRole);
        item->setData(e.where, WhereRole);
        item->setData(e.kind == CommandIndex::Kind::Choice || e.kind == CommandIndex::Kind::Number
                          ? CommandIndex::valueText(e)
                          : QString(),
                      ValueRole);
        item->setData(e.shortcut, KeyRole);
        item->setData(int(e.kind), KindRole);
        item->setData(e.enabled, EnabledRole);
        item->setData(e.value == QLatin1String("on"), OnRole);
        QString tip = e.where;
        if (!e.enabled) tip += "\n" + T("Gerade nicht verfügbar");
        item->setToolTip(tip);
        m_model->appendRow(item);
    }
    if (m_model->rowCount()) m_list->setCurrentIndex(m_model->index(0, 0));
    m_hint->setText(query.isEmpty() ? (rows.isEmpty() ? T("Tippe, um Befehle, Schalter und Einstellungen zu finden – "
                                                          "auf Deutsch oder Englisch.")
                                                      : QString())
                                    : rows.isEmpty() ? T("Nichts gefunden.")
                                                     : QString());
    m_hint->setVisible(!m_hint->text().isEmpty());
    if (isVisible()) place();
}

QStringList CommandPalette::shownIds() const
{
    QStringList ids;
    for (int row = 0; row < m_model->rowCount(); ++row) ids << m_model->item(row)->data(IdRole).toString();
    return ids;
}

QString CommandPalette::currentId() const
{
    const QModelIndex i = m_list->currentIndex();
    return i.isValid() ? i.data(IdRole).toString() : QString();
}

void CommandPalette::step(int rows)
{
    const int n = m_model->rowCount();
    if (!n) return;
    const int row = std::clamp(m_list->currentIndex().row() + rows, 0, n - 1);
    m_list->setCurrentIndex(m_model->index(row, 0));
    m_list->scrollTo(m_list->currentIndex());
}

void CommandPalette::choose()
{
    const QString id = currentId();
    if (id.isEmpty()) return;
    dismiss();
    emit chosen(id);
}

bool CommandPalette::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == parentWidget() && event->type() == QEvent::Resize && isVisible()) place();
    if (watched == m_field && (event->type() == QEvent::KeyPress || event->type() == QEvent::ShortcutOverride)) {
        auto* k = static_cast<QKeyEvent*>(event);
        const int page = std::max(1, m_list->height() / std::max(1, fontMetrics().height() + 12) - 1);
        // Ours, before any window shortcut on these keys (Up/Down/Enter/Esc are bound in the timeline)
        const bool own = k->modifiers() == Qt::NoModifier || k->modifiers() == Qt::KeypadModifier;
        switch (k->key()) {
        case Qt::Key_Escape:
        case Qt::Key_Up:
        case Qt::Key_Down:
        case Qt::Key_PageUp:
        case Qt::Key_PageDown:
        case Qt::Key_Return:
        case Qt::Key_Enter:
            if (!own) break;
            if (event->type() == QEvent::ShortcutOverride) {
                event->accept();
                return true;
            }
            if (k->key() == Qt::Key_Escape) dismiss();
            else if (k->key() == Qt::Key_Up) step(-1);
            else if (k->key() == Qt::Key_Down) step(1);
            else if (k->key() == Qt::Key_PageUp) step(-page);
            else if (k->key() == Qt::Key_PageDown) step(page);
            else choose();
            return true;
        default:
            break;
        }
    }
    return QFrame::eventFilter(watched, event);
}
