// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Media Pool › Insert as slideshow (core/Slideshow.h): how long each picture stays, the transition, the motion, how
// the pictures fit and their order. Remembers the choices (settings "slideshow/").

#include "core/Slideshow.h"

#include <QDialog>

class QComboBox;
class QDoubleSpinBox;

class SlideshowDialog : public QDialog {
    Q_OBJECT
public:
    explicit SlideshowDialog(int pictures, QWidget* parent = nullptr);
    Slideshow::Options options() const;
    void accept() override;

private:
    QDoubleSpinBox* m_each;
    QComboBox* m_transition;
    QDoubleSpinBox* m_transitionLength;
    QComboBox* m_motion;
    QComboBox* m_fit;
    QComboBox* m_order;
};
