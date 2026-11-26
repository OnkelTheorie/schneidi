// SPDX-License-Identifier: AGPL-3.0-only
#include "ui/SmartBinDialog.h"

#include "core/I18n.h"

#include <QActionGroup>
#include <QCheckBox>
#include <QComboBox>
#include <QDateEdit>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QPushButton>
#include <QToolButton>
#include <QVBoxLayout>

#include <functional>
#include <tuple>

namespace {

// A colour square; ticked (the icon's On state, which a menu shows for a checked entry): a bold check mark over it.
// With an icon the style draws no check box of its own, only a faint frame - the chosen ones could not be told apart
QIcon swatch(const QColor& c)
{
    const auto draw = [&c](bool ticked) {
        QPixmap pm(32, 32);
        pm.setDevicePixelRatio(2);
        pm.fill(Qt::transparent);
        QPainter p(&pm);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(QColor(0, 0, 0, 120));
        p.setBrush(c);
        p.drawRoundedRect(QRectF(1.5, 1.5, 13, 13), 3, 3);
        if (ticked) {
            QPainterPath check;
            check.moveTo(4, 8.3);
            check.lineTo(6.8, 11);
            check.lineTo(12.2, 4.8);
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(QColor(0, 0, 0, 200), 3.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            p.drawPath(check);
            p.setPen(QPen(Qt::white, 2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            p.drawPath(check);
        }
        return pm;
    };
    QIcon icon;
    icon.addPixmap(draw(false), QIcon::Normal, QIcon::Off);
    icon.addPixmap(draw(true), QIcon::Normal, QIcon::On);
    icon.addPixmap(draw(false), QIcon::Active, QIcon::Off);
    icon.addPixmap(draw(true), QIcon::Active, QIcon::On);
    return icon;
}

// A choice box whose list is a menu of ticked entries (they stay ticked while the menu is open); it shows the ticked
// ones' names. A combo box, not a tool button: it looks like the dialog's other choices (frame, text left, arrow)
class TickBox : public QComboBox {
public:
    explicit TickBox(QWidget* parent) : QComboBox(parent), m_menu(new QMenu(this)) {}
    QMenu* menu() const { return m_menu; }
    void showPopup() override
    {
        m_menu->setMinimumWidth(width());
        m_menu->popup(mapToGlobal(QPoint(0, height())));
    }
    void hidePopup() override { m_menu->hide(); }

private:
    QMenu* m_menu;
};

// A plain choice box whose list is a menu like the tick boxes' (the current entry checked), so "Nur in" looks like
// Flags and Clipfarbe next to it rather than a list with another highlight
class MenuBox : public QComboBox {
public:
    using QComboBox::QComboBox;
    void showPopup() override
    {
        auto* menu = new QMenu(this);
        menu->setAttribute(Qt::WA_DeleteOnClose);
        menu->setObjectName("smart_bin_menu");
        menu->setMinimumWidth(width());
        auto* group = new QActionGroup(menu);
        for (int i = 0; i < count(); ++i) {
            QAction* a = menu->addAction(itemText(i));
            a->setCheckable(true);
            a->setChecked(i == currentIndex());
            group->addAction(a);
            connect(a, &QAction::triggered, this, [this, i] {
                if (i == currentIndex()) return;
                setCurrentIndex(i);
                emit activated(i);
            });
        }
        menu->popup(mapToGlobal(QPoint(0, height())));
    }
};

QComboBox* tickMenu(QWidget* parent, const QList<std::tuple<QString, QString, QColor>>& entries, const QSet<QString>& on,
                    const std::function<void()>& changed)
{
    auto* b = new TickBox(parent);
    b->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    b->setMinimumContentsLength(8);
    b->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    QMenu* menu = b->menu();
    const auto label = [b, menu] {
        QStringList names;
        for (QAction* a : menu->actions())
            if (a->isChecked()) names << a->text();
        b->clear();
        b->addItem(names.isEmpty() ? T("Egal") : names.join(", "));
        b->setToolTip(names.size() > 1 ? names.join(", ") : QString());
    };
    for (const auto& [id, name, color] : entries) {
        QAction* a = menu->addAction(color.isValid() ? swatch(color) : QIcon(), name);
        a->setCheckable(true);
        a->setChecked(on.contains(id));
        a->setData(id);
        QObject::connect(a, &QAction::toggled, b, [label, changed] {
            label();
            changed();
        });
    }
    label();
    return b;
}

QSet<QString> ticked(QComboBox* b)
{
    QSet<QString> ids;
    for (QAction* a : static_cast<TickBox*>(b)->menu()->actions())
        if (a->isChecked()) ids.insert(a->data().toString());
    return ids;
}

QDoubleSpinBox* spin(double max, double value, int decimals, const QString& suffix)
{
    auto* s = new QDoubleSpinBox;
    s->setRange(0, max);
    s->setDecimals(decimals);
    s->setValue(value);
    s->setSuffix(suffix);
    s->setSpecialValueText(T("–")); // 0 = no limit
    return s;
}

} // namespace

SmartBinDialog::SmartBinDialog(const QString& name, const SmartRules& r, const QVector<std::pair<int, QString>>& bins,
                               QWidget* parent)
    : QDialog(parent)
{
    setWindowTitle(T("Smart Bin"));
    setObjectName("smart_bin_dialog");
    auto* form = new QFormLayout;
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    const auto changed = [this] { updateSummary(); };

    m_name = new QLineEdit(name);
    m_name->setObjectName("smart_name");
    m_name->setPlaceholderText(T("Name"));
    form->addRow(T("Name"), m_name);
    m_match = new QComboBox;
    m_match->setObjectName("smart_match");
    m_match->addItem(T("Alle Regeln müssen passen"), false);
    m_match->addItem(T("Eine Regel reicht"), true);
    m_match->setCurrentIndex(r.any ? 1 : 0);
    form->addRow(T("Verknüpfung"), m_match);
    // Where it looks: a bin and its sub-bins, or the whole project (always, whatever the link above says)
    m_bin = new MenuBox;
    m_bin->setObjectName("smart_bin");
    m_bin->addItem(T("Ganzes Projekt"), 0);
    for (const auto& [id, path] : bins) m_bin->addItem(path, id);
    if (r.bin > 0 && m_bin->findData(r.bin) < 0) m_bin->addItem(T("Gelöschter Ordner"), r.bin);
    m_bin->setCurrentIndex(std::max(0, m_bin->findData(r.bin)));
    m_bin->setToolTip(T("Nur Clips in diesem Ordner und seinen Unterordnern"));
    connect(m_bin, &QComboBox::currentIndexChanged, this, changed);
    form->addRow(T("Nur in"), m_bin);

    m_words = new QLineEdit(r.words);
    m_words->setObjectName("smart_words");
    m_words->setPlaceholderText(T("Name, Farbe, Format … (wie die Suche)"));
    form->addRow(T("Suchwörter"), m_words);

    auto* kindRow = new QHBoxLayout;
    kindRow->setSpacing(4);
    const struct { unsigned kind; const char* name; } kinds[] = {{PoolFilter::Video, N_("Video")},
                                                                {PoolFilter::Audio, N_("Audio")},
                                                                {PoolFilter::Image, N_("Standbilder")},
                                                                {PoolFilter::Timeline, N_("Timelines")}};
    for (const auto& k : kinds) {
        auto* b = new QToolButton;
        b->setText(T(k.name));
        b->setCheckable(true);
        b->setChecked(r.kinds & k.kind);
        connect(b, &QToolButton::toggled, this, changed);
        kindRow->addWidget(b);
        m_kinds.insert(k.kind, b);
    }
    kindRow->addStretch(1);
    form->addRow(T("Art"), kindRow);

    QList<std::tuple<QString, QString, QColor>> flags, colors;
    for (const auto& f : kFlagColors) flags.append({QString::fromLatin1(f.id), T(f.name), QColor::fromRgba(f.rgb)});
    for (const auto& c : kTrackColors) colors.append({QString::fromLatin1(c.id), T(c.name), QColor::fromRgba(c.rgb)});
    colors.append({QString::fromLatin1(PoolFilter::NoColor), T("Ohne Clipfarbe"), QColor()});
    m_flags = tickMenu(this, flags, r.flags, changed);
    m_flags->setObjectName("smart_flags");
    form->addRow(T("Flags (eine davon)"), m_flags);
    m_colors = tickMenu(this, colors, r.colors, changed);
    m_colors->setObjectName("smart_colors");
    form->addRow(T("Clipfarbe (eine davon)"), m_colors);

    const auto choice = [&](const char* object, std::initializer_list<std::pair<QString, int>> items, int value) {
        auto* box = new QComboBox;
        box->setObjectName(object);
        for (const auto& [text, v] : items) box->addItem(text, v);
        box->setCurrentIndex(std::max(0, box->findData(value)));
        connect(box, &QComboBox::currentIndexChanged, this, changed);
        return box;
    };
    m_used = choice("smart_used", {{T("Egal"), -1}, {T("In einer Timeline"), 1}, {T("Unbenutzt"), 0}}, r.used);
    form->addRow(T("Verwendung"), m_used);
    m_shape = choice("smart_shape",
                     {{T("Egal"), int(SmartRules::Shape::Any)},
                      {T("Querformat"), int(SmartRules::Shape::Landscape)},
                      {T("Hochformat"), int(SmartRules::Shape::Portrait)},
                      {T("Quadratisch"), int(SmartRules::Shape::Square)}},
                     int(r.shape));
    form->addRow(T("Bildformat"), m_shape);
    m_size = choice("smart_size", {{T("Egal"), 0}, {"720p", 720}, {"1080p", 1080}, {"1440p", 1440}, {"2160p (4K)", 2160}},
                    r.minSize);
    if (m_size->findData(r.minSize) < 0) { // an own value (op smart_bin) stays
        m_size->addItem(QString("%1p").arg(r.minSize), r.minSize);
        m_size->setCurrentIndex(m_size->count() - 1);
    }
    form->addRow(T("Mindestens"), m_size);

    const auto range = [&](QDoubleSpinBox* a, QDoubleSpinBox* b) {
        auto* row = new QHBoxLayout;
        row->setSpacing(4);
        row->addWidget(new QLabel(T("von")));
        row->addWidget(a, 1);
        row->addWidget(new QLabel(T("bis")));
        row->addWidget(b, 1);
        connect(a, &QDoubleSpinBox::valueChanged, this, changed);
        connect(b, &QDoubleSpinBox::valueChanged, this, changed);
        return row;
    };
    m_minFps = spin(1000, r.minFps, 2, " fps");
    m_maxFps = spin(1000, r.maxFps, 2, " fps");
    m_minFps->setObjectName("smart_min_fps");
    m_maxFps->setObjectName("smart_max_fps");
    form->addRow(T("Bildrate"), range(m_minFps, m_maxFps));
    m_minSeconds = spin(1e6, r.minSeconds, 1, T(" s"));
    m_maxSeconds = spin(1e6, r.maxSeconds, 1, T(" s"));
    m_minSeconds->setObjectName("smart_min_seconds");
    m_maxSeconds->setObjectName("smart_max_seconds");
    form->addRow(T("Dauer"), range(m_minSeconds, m_maxSeconds));
    m_transcript = choice("smart_transcript", {{T("Egal"), -1}, {T("Mit Sprache"), 1}, {T("Ohne Transkript"), 0}}, r.transcript);
    form->addRow(T("Transkript"), m_transcript);

    auto* dates = new QHBoxLayout;
    dates->setSpacing(4);
    const QDate today = QDate::currentDate();
    m_fromOn = new QCheckBox(T("ab"));
    m_from = new QDateEdit(r.from.isValid() ? r.from : today.addDays(-7));
    m_toOn = new QCheckBox(T("bis"));
    m_to = new QDateEdit(r.to.isValid() ? r.to : today);
    m_fromOn->setChecked(r.from.isValid());
    m_toOn->setChecked(r.to.isValid());
    for (QDateEdit* d : {m_from, m_to}) {
        d->setCalendarPopup(true);
        d->setDisplayFormat("yyyy-MM-dd");
        connect(d, &QDateEdit::dateChanged, this, changed);
    }
    for (QCheckBox* c : {m_fromOn, m_toOn}) connect(c, &QCheckBox::toggled, this, changed);
    dates->addWidget(m_fromOn);
    dates->addWidget(m_from, 1);
    dates->addWidget(m_toOn);
    dates->addWidget(m_to, 1);
    form->addRow(T("Dateidatum"), dates);
    connect(m_words, &QLineEdit::textChanged, this, changed);
    connect(m_match, &QComboBox::currentIndexChanged, this, changed);

    m_note = new QLabel;
    m_note->setObjectName("smart_note");
    m_note->setWordWrap(true);
    m_note->setVisible(false);
    m_summary = new QLabel;
    m_summary->setObjectName("smart_summary");
    m_summary->setWordWrap(true);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    auto* lay = new QVBoxLayout(this);
    lay->addWidget(m_note);
    lay->addLayout(form);
    lay->addWidget(m_summary);
    lay->addWidget(buttons);
    updateSummary();
}

QString SmartBinDialog::name() const
{
    return m_name->text().trimmed();
}

SmartRules SmartBinDialog::rules() const
{
    SmartRules r;
    r.any = m_match->currentData().toBool();
    r.words = m_words->text().trimmed();
    r.bin = m_bin->currentData().toInt();
    for (auto it = m_kinds.begin(); it != m_kinds.end(); ++it)
        if (it.value()->isChecked()) r.kinds |= it.key();
    r.flags = ticked(m_flags);
    r.colors = ticked(m_colors);
    r.used = m_used->currentData().toInt();
    r.shape = SmartRules::Shape(m_shape->currentData().toInt());
    r.minSize = m_size->currentData().toInt();
    r.minFps = m_minFps->value();
    r.maxFps = m_maxFps->value();
    r.minSeconds = m_minSeconds->value();
    r.maxSeconds = m_maxSeconds->value();
    if (r.maxFps > 0 && r.minFps > r.maxFps) std::swap(r.minFps, r.maxFps);
    if (r.maxSeconds > 0 && r.minSeconds > r.maxSeconds) std::swap(r.minSeconds, r.maxSeconds);
    r.transcript = m_transcript->currentData().toInt();
    if (m_fromOn->isChecked()) r.from = m_from->date();
    if (m_toOn->isChecked()) r.to = m_to->date();
    if (r.from.isValid() && r.to.isValid() && r.from > r.to) std::swap(r.from, r.to);
    return r;
}

void SmartBinDialog::updateSummary()
{
    const SmartRules r = rules();
    const QString s = SmartBins::summary(r, r.bin > 0 && m_bin->currentIndex() > 0 ? m_bin->currentText() : QString());
    m_summary->setText(s.isEmpty() ? T("Ohne Regeln: zeigt alle Clips des Projekts") : T("Zeigt: %1").arg(s));
}

void SmartBinDialog::setNote(const QString& note)
{
    m_note->setText(note);
    m_note->setVisible(!note.isEmpty());
}

void SmartBinDialog::accept()
{
    if (m_nameCheck)
        if (const QString why = m_nameCheck(name()); !why.isEmpty()) {
            setNote(why);
            m_name->setFocus();
            m_name->selectAll();
            return;
        }
    QDialog::accept();
}
