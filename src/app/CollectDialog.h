// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// File › Collect project with media (core/ProjectCollect.h): where to (a new folder, or a ZIP), what (what the timelines
// use, or the whole Media Pool) and how much that is before anything is copied. Remembers the folder and the choices
// (settings "collect/"). The files are counted and the target looked at in the thread pool (many files, a network
// drive): the window never waits; Collect is enabled once both answers for what is shown now are in.

#include "core/ProjectCollect.h"

#include <QDialog>

#include <optional>

class QCheckBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QRadioButton;
class QTimer;

class CollectDialog : public QDialog {
    Q_OBJECT
public:
    // name: the project's name (the folder's suggestion); dir: where to put it when nothing is remembered
    CollectDialog(const ProjectData& data, const QString& name, const QString& dir, QWidget* parent = nullptr);
    QString path() const; // the folder to make (or the .zip)
    ProjectCollect::Options options() const;

    void accept() override;

private:
    // What the target is like (from a worker): checked for this text and choice
    struct Target {
        QString path;
        bool zip = false;
        qint64 free = -1; // bytes free there, -1 = unknown
        ProjectCollect::Target where; // where it goes, what is taken, can it be written
    };
    void startPlans(const ProjectData& data); // both plans (used / whole pool) in a worker
    void checkTarget();                       // the target in a worker (numbered: older answers are dropped)
    void refresh();                           // the text and the Collect button from what is known
    void fitHeight();                         // grows to fit the text (it gets longer once counted)
    void browse();

    QString m_name;
    std::optional<ProjectCollect::Plan> m_plans[2]; // [allPool]; empty = still counting
    std::optional<Target> m_target;
    int m_targetGeneration = 0;
    QTimer* m_typing = nullptr; // a pause in typing before the target is looked at
    QLineEdit* m_path;
    QRadioButton* m_used;
    QRadioButton* m_all;
    QCheckBox* m_zip;
    QLabel* m_size;
    QPushButton* m_ok;
};
