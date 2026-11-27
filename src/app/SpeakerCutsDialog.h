// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Timeline › Multicam › "Nach Sprecher schneiden…": asks for the wide-shot angle, minimum shot length, sensitivity
// above room noise and range (whole clip or In/Out) for edit op `speaker_cuts`. Notes angles without own sound and
// disables OK when fewer than two angles have sound. Remembers the last choices for the session.

#include "core/Types.h"

#include <QDialog>
#include <QString>

class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QPushButton;
class QRadioButton;
class QSpinBox;

class SpeakerCutsDialog : public QDialog {
    Q_OBJECT
public:
    SpeakerCutsDialog(const Sequence& multicam, bool hasInOut, QWidget* parent = nullptr);

    int wideAngle() const; // 0-based angle index, or -1 for none
    double minShotSeconds() const;
    int aboveDb() const;
    bool useInOut() const;

    void accept() override;

private:
    QComboBox* m_wide = nullptr;
    QDoubleSpinBox* m_minShot = nullptr;
    QSpinBox* m_aboveDb = nullptr;
    QRadioButton* m_whole = nullptr;
    QRadioButton* m_inOut = nullptr;
    QLabel* m_note = nullptr;
    QPushButton* m_ok = nullptr;
    bool m_hasInOut = false;
};
