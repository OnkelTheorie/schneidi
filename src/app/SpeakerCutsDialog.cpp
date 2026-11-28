// SPDX-License-Identifier: AGPL-3.0-only
#include "app/SpeakerCutsDialog.h"

#include "app/Theme.h"
#include "core/I18n.h"

#include <QButtonGroup>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QLabel>
#include <QPushButton>
#include <QRadioButton>
#include <QSpinBox>
#include <QVBoxLayout>

namespace {

struct SessionDefaults {
    QString wideName; // empty = none
    double minShotS = 2.0;
    int aboveDb = 10;
    bool inOut = false;
};

SessionDefaults& sessionDefaults()
{
    static SessionDefaults d;
    return d;
}

bool angleHasSound(const Sequence& multicam, const MulticamAngle& angle)
{
    for (int t : angle.audioTracks)
        if (t >= 0 && t < multicam.timeline.audio.size() && !multicam.timeline.audio[t].clips.isEmpty()) return true;
    return false;
}

QString angleLabel(const MulticamAngle& angle, int index)
{
    return angle.name.isEmpty() ? T("Winkel %1").arg(index + 1) : angle.name;
}

} // namespace

SpeakerCutsDialog::SpeakerCutsDialog(const Sequence& multicam, bool hasInOut, QWidget* parent)
    : QDialog(parent), m_hasInOut(hasInOut)
{
    setObjectName("speaker_cuts_dialog");
    setWindowTitle(T("Nach Sprecher schneiden"));
    const SessionDefaults& def = sessionDefaults();

    auto* form = new QFormLayout;

    m_wide = new QComboBox;
    m_wide->setObjectName("speaker_cuts_wide");
    m_wide->addItem(T("keine"), -1);
    m_wide->setToolTip(T("Winkel, der gezeigt wird, wenn mehrere gleichzeitig sprechen oder noch niemand spricht."));
    int soundAngles = 0;
    QStringList silentAngles;
    int restoredWide = 0;
    for (int i = 0; i < multicam.angles.size(); ++i) {
        const MulticamAngle& a = multicam.angles[i];
        const QString name = angleLabel(a, i);
        m_wide->addItem(name, i);
        if (!def.wideName.isEmpty() && name == def.wideName) restoredWide = i + 1;
        if (angleHasSound(multicam, a)) ++soundAngles;
        else silentAngles << name;
    }
    m_wide->setCurrentIndex(restoredWide);
    form->addRow(T("Totale"), m_wide);

    m_minShot = new QDoubleSpinBox;
    m_minShot->setObjectName("speaker_cuts_min_shot");
    m_minShot->setRange(0.5, 10.0);
    m_minShot->setSingleStep(0.5);
    m_minShot->setDecimals(1);
    m_minShot->setSuffix(T(" s"));
    m_minShot->setValue(def.minShotS);
    form->addRow(T("Mindestdauer einer Einstellung"), m_minShot);

    m_aboveDb = new QSpinBox;
    m_aboveDb->setObjectName("speaker_cuts_above_db");
    m_aboveDb->setRange(1, 40);
    m_aboveDb->setSuffix(T(" dB"));
    m_aboveDb->setValue(def.aboveDb);
    m_aboveDb->setToolTip(T("Wie weit eine Stimme über dem Raumrauschen ihres Mikros liegen muss. Weniger = empfindlicher"));
    form->addRow(T("Stimme über Rauschen"), m_aboveDb); // "sensitivity" in dB read the wrong way round

    m_whole = new QRadioButton(T("Ganzer Clip"));
    m_whole->setObjectName("speaker_cuts_whole");
    m_inOut = new QRadioButton(T("Zwischen In und Out"));
    m_inOut->setObjectName("speaker_cuts_inout");
    m_inOut->setEnabled(hasInOut);
    auto* rangeGroup = new QButtonGroup(this);
    rangeGroup->addButton(m_whole);
    rangeGroup->addButton(m_inOut);
    (hasInOut && def.inOut ? m_inOut : m_whole)->setChecked(true);
    auto* rangeBox = new QVBoxLayout;
    rangeBox->setContentsMargins(0, 0, 0, 0);
    rangeBox->addWidget(m_whole);
    rangeBox->addWidget(m_inOut);
    form->addRow(T("Bereich"), rangeBox);

    const QString grayStyle = QString("color: %1;").arg(Theme::textDim.name());

    m_note = new QLabel;
    m_note->setObjectName("speaker_cuts_note");
    m_note->setWordWrap(true);
    m_note->setStyleSheet(grayStyle);
    if (soundAngles < 2) {
        m_note->setText(T("Nach Sprecher schneiden braucht pro Person ein eigenes Mikro: mindestens zwei Winkel mit Ton."));
    } else if (silentAngles.size() == 1) {
        m_note->setText(T("Winkel %1 hat keinen eigenen Ton und wird nur als Totale gezeigt.").arg(silentAngles.first()));
    } else if (silentAngles.size() > 1) {
        m_note->setText(T("Winkel %1 haben keinen eigenen Ton und werden nur als Totale gezeigt.").arg(silentAngles.join(", ")));
    } else {
        m_note->hide();
    }

    auto* fixedHint = new QLabel(T("Nur das Bild wird geschnitten, der Ton bleibt auf einem Winkel."));
    fixedHint->setObjectName("speaker_cuts_hint");
    fixedHint->setWordWrap(true);
    fixedHint->setStyleSheet(grayStyle);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    m_ok = buttons->button(QDialogButtonBox::Ok);
    m_ok->setObjectName("speaker_cuts_ok");
    m_ok->setText(T("Übernehmen"));
    m_ok->setEnabled(soundAngles >= 2);
    buttons->button(QDialogButtonBox::Cancel)->setText(T("Abbrechen"));
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

    auto* lay = new QVBoxLayout(this);
    lay->addLayout(form);
    lay->addWidget(m_note);
    lay->addWidget(fixedHint);
    lay->addWidget(buttons);
    setMinimumWidth(440);
}

int SpeakerCutsDialog::wideAngle() const { return m_wide->currentData().toInt(); }

double SpeakerCutsDialog::minShotSeconds() const { return m_minShot->value(); }

int SpeakerCutsDialog::aboveDb() const { return m_aboveDb->value(); }

bool SpeakerCutsDialog::useInOut() const { return m_hasInOut && m_inOut->isChecked(); }

void SpeakerCutsDialog::accept()
{
    SessionDefaults& def = sessionDefaults();
    def.wideName = wideAngle() >= 0 ? m_wide->currentText() : QString();
    def.minShotS = minShotSeconds();
    def.aboveDb = aboveDb();
    if (m_hasInOut) def.inOut = useInOut();
    QDialog::accept();
}
