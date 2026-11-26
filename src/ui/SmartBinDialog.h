// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// The rules of a smart bin (core/SmartBins.h) to set: name, search words, kind, flags, clip colours, use in a
// timeline, shape, size, frame rate, length, transcript, file date, and whether all or any must match. An empty rule
// (nothing ticked, "Egal", 0) is no rule. The summary at the bottom says in words what the bin will show.

#include "core/SmartBins.h"

#include <QDialog>
#include <QHash>
#include <QVector>

#include <functional>
#include <utility>

class QCheckBox;
class QComboBox;
class QDateEdit;
class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class QToolButton;

class SmartBinDialog : public QDialog {
    Q_OBJECT
public:
    // bins: the project's bins to limit it to (id, path as shown), in the tree's order
    SmartBinDialog(const QString& name, const SmartRules& rules, const QVector<std::pair<int, QString>>& bins = {},
                   QWidget* parent = nullptr);
    QString name() const;
    SmartRules rules() const;
    void setNote(const QString& note); // a hint above the rules (empty = none)
    // Why the name cannot be taken (empty = it can): OK then says so and keeps the dialog open
    void setNameCheck(std::function<QString(const QString&)> check) { m_nameCheck = std::move(check); }
    void accept() override;

private:
    void updateSummary();

    QLineEdit* m_name;
    QComboBox* m_match;
    QComboBox* m_bin;
    QLabel* m_note;
    QLineEdit* m_words;
    QHash<unsigned, QToolButton*> m_kinds;
    QComboBox* m_flags;  // (ticked entries: a menu)
    QComboBox* m_colors;
    QComboBox* m_used;
    QComboBox* m_shape;
    QComboBox* m_size;
    QDoubleSpinBox *m_minFps, *m_maxFps, *m_minSeconds, *m_maxSeconds;
    QComboBox* m_transcript;
    QCheckBox *m_fromOn, *m_toOn;
    QDateEdit *m_from, *m_to;
    QLabel* m_summary;
    std::function<QString(const QString&)> m_nameCheck;
};
