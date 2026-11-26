// SPDX-License-Identifier: AGPL-3.0-only
#include "app/SlideshowDialog.h"

#include "core/I18n.h"

#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QLabel>
#include <QPushButton>
#include <QSettings>
#include <QVBoxLayout>

namespace {

template <typename Info, size_t N>
QComboBox* choices(const Info (&list)[N], const QString& current, const char* objectName)
{
    auto* box = new QComboBox;
    box->setObjectName(objectName);
    for (const Info& i : list) box->addItem(T(i.name), QString::fromLatin1(i.id));
    box->setCurrentIndex(std::max(0, box->findData(current)));
    return box;
}

template <typename Info, size_t N, typename E>
E chosen(const QComboBox* box, const Info (&list)[N], E Info::*member)
{
    const QString id = box->currentData().toString();
    for (const Info& i : list)
        if (id == QLatin1String(i.id)) return i.*member;
    return list[0].*member;
}

} // namespace

SlideshowDialog::SlideshowDialog(int pictures, QWidget* parent) : QDialog(parent)
{
    setWindowTitle(T("Als Diashow einfügen"));
    QSettings settings;
    const Slideshow::Options def;
    auto* root = new QVBoxLayout(this);
    root->addWidget(new QLabel(T("%1 Bilder nacheinander am Abspielkopf einfügen.").arg(pictures)));
    auto* form = new QFormLayout;
    m_each = new QDoubleSpinBox;
    m_each->setObjectName("slideshow_each");
    m_each->setRange(0.5, 60);
    m_each->setSingleStep(0.5);
    m_each->setDecimals(1);
    m_each->setSuffix(" s");
    m_each->setValue(settings.value("slideshow/each", def.eachSeconds).toDouble());
    form->addRow(T("Dauer je Bild:"), m_each);
    m_transition = new QComboBox;
    m_transition->setObjectName("slideshow_transition");
    m_transition->addItem(T("Kein Übergang"), "none");
    m_transition->addItem(T("Überblendung"), "dissolve"); // not "Überblenden": that one is frame blending
    m_transition->setCurrentIndex(settings.value("slideshow/transition", "dissolve").toString() == "none" ? 0 : 1);
    form->addRow(T("Übergang:"), m_transition);
    m_transitionLength = new QDoubleSpinBox;
    m_transitionLength->setObjectName("slideshow_transition_length");
    m_transitionLength->setRange(0.1, 5);
    m_transitionLength->setSingleStep(0.1);
    m_transitionLength->setDecimals(1);
    m_transitionLength->setSuffix(" s");
    m_transitionLength->setValue(settings.value("slideshow/transitionLength", def.transitionSeconds).toDouble());
    form->addRow(T("Länge des Übergangs:"), m_transitionLength);
    m_motion = choices(Slideshow::kMotions, settings.value("slideshow/motion", "ken_burns").toString(), "slideshow_motion");
    form->addRow(T("Bewegung:"), m_motion);
    m_fit = choices(Slideshow::kFits, settings.value("slideshow/fit", "auto").toString(), "slideshow_fit");
    m_fit->setToolTip(T("Automatisch: füllt das Bild, wenn dabei höchstens ein Viertel wegfällt; Hochformat-Fotos in "
                        "einer Querformat-Timeline kommen ganz, mit unscharfem Hintergrund"));
    form->addRow(T("Einpassen:"), m_fit);
    m_order = choices(Slideshow::kOrders, settings.value("slideshow/order", "name").toString(), "slideshow_order");
    m_order->setToolTip(T("Aufnahmezeit: aus den EXIF-Daten des Fotos, sonst die Zeit der Datei"));
    form->addRow(T("Reihenfolge:"), m_order);
    root->addLayout(form);
    auto* hint = new QLabel(T("Die Bewegung besteht aus normalen Keyframes (Zoom, Position) am Anfang und Ende jedes "
                              "Bildes: im Inspector änderbar."));
    hint->setWordWrap(true);
    hint->setForegroundRole(QPalette::PlaceholderText);
    root->addWidget(hint);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText(T("Diashow einfügen")); // not "Einfügen": that one is Paste
    root->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, this, &SlideshowDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    const auto follow = [this] { m_transitionLength->setEnabled(m_transition->currentData().toString() != "none"); };
    connect(m_transition, &QComboBox::currentIndexChanged, this, follow);
    follow();
}

Slideshow::Options SlideshowDialog::options() const
{
    Slideshow::Options o;
    o.eachSeconds = m_each->value();
    o.transitionSeconds = m_transition->currentData().toString() == "none" ? 0 : m_transitionLength->value();
    o.motion = chosen(m_motion, Slideshow::kMotions, &Slideshow::MotionInfo::motion);
    o.fit = chosen(m_fit, Slideshow::kFits, &Slideshow::FitInfo::fit);
    o.order = chosen(m_order, Slideshow::kOrders, &Slideshow::OrderInfo::order);
    return o;
}

void SlideshowDialog::accept()
{
    QSettings settings;
    settings.setValue("slideshow/each", m_each->value());
    settings.setValue("slideshow/transition", m_transition->currentData().toString());
    settings.setValue("slideshow/transitionLength", m_transitionLength->value());
    settings.setValue("slideshow/motion", m_motion->currentData().toString());
    settings.setValue("slideshow/fit", m_fit->currentData().toString());
    settings.setValue("slideshow/order", m_order->currentData().toString());
    QDialog::accept();
}
