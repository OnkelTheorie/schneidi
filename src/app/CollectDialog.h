// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// File › Collect project with media (core/ProjectCollect.h): where to (a new folder, or a ZIP), what (what the timelines
// use, or the whole Media Pool) and how much that is before anything is copied. Remembers the folder and the choices
// (settings "collect/").

#include "core/ProjectCollect.h"

#include <QDialog>

class QCheckBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QRadioButton;

class CollectDialog : public QDialog {
    Q_OBJECT
public:
    // name: the project's name (the folder's suggestion); dir: where to put it when nothing is remembered
    CollectDialog(const ProjectData& data, const QString& name, const QString& dir, QWidget* parent = nullptr);
    QString path() const; // the folder to make (or the .zip)
    ProjectCollect::Options options() const;

    void accept() override;

private:
    void update();
    void browse();

    const ProjectData& m_data;
    QString m_name;
    QLineEdit* m_path;
    QRadioButton* m_used;
    QRadioButton* m_all;
    QCheckBox* m_zip;
    QLabel* m_size;
    QPushButton* m_ok;
};
