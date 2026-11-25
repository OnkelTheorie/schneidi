// SPDX-License-Identifier: AGPL-3.0-only
// MainWindow: Media Pool › Insert as slideshow (core/Slideshow.h, Editor::addSlideshow)
#include "app/MainWindow.h"
#include "app/SlideshowDialog.h"
#include "core/Editor.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "ui/timeline/TimelinePanel.h"
#include "ui/timeline/TimelineView.h"

#include <QSet>
#include <QStatusBar>

void MainWindow::insertSlideshow(const QStringList& pictures)
{
    if (pictures.isEmpty()) return;
    SlideshowDialog dialog(int(pictures.size()), this);
    if (dialog.exec() != QDialog::Accepted) return;
    const Slideshow::Options o = dialog.options();
    const QStringList files = Slideshow::ordered(pictures, o.order);
    const QVector<int> ids = m_editor->addSlideshow(files, m_timeline->view()->playhead(), m_editor->targetVideoTrack(), o);
    if (ids.isEmpty()) return;
    m_selection->set(QSet<int>(ids.begin(), ids.end()));
    statusBar()->showMessage(T("Diashow mit %1 Bildern eingefügt").arg(ids.size()), 5000);
}
