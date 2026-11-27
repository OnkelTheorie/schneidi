// SPDX-License-Identifier: AGPL-3.0-only
// MainWindow: Media Pool › Insert as slideshow (core/Slideshow.h, Editor::addSlideshow)
#include "app/MainWindow.h"
#include "app/SlideshowDialog.h"
#include "core/Editor.h"
#include "core/I18n.h"
#include "core/NestedLoop.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "ui/timeline/TimelinePanel.h"
#include "ui/timeline/TimelineView.h"

#include <QEventLoop>
#include <QMutex>
#include <QProgressDialog>
#include <QSet>
#include <QStatusBar>
#include <QThreadPool>
#include <QTimer>

#include <atomic>
#include <memory>

namespace {

// The capture times read in a worker (a few hundred KB of each photo: hundreds of them from a card or a NAS take a
// while): the window keeps drawing, a progress dialog shows how far and can cancel. nullopt = canceled.
std::optional<QHash<QString, QDateTime>> readCaptureTimes(const QStringList& files, QWidget* parent)
{
    struct State {
        std::atomic<bool> cancel{false}, finished{false};
        std::atomic<int> done{0};
        QMutex mutex;
        std::optional<QHash<QString, QDateTime>> times; // set by the worker before `finished`
    };
    auto state = std::make_shared<State>();
    QThreadPool::globalInstance()->start([state, files] {
        auto times = Slideshow::captureTimes(files, [&state](int done, int) {
            state->done = done;
            return !state->cancel.load();
        });
        {
            QMutexLocker lock(&state->mutex);
            state->times = std::move(times);
        }
        state->finished = true;
    });
    QProgressDialog progress(T("Aufnahmezeiten werden gelesen…"), T("Abbrechen"), 0, int(files.size()), parent);
    progress.setWindowTitle(T("Als Diashow einfügen"));
    progress.setWindowModality(Qt::WindowModal);
    progress.setMinimumDuration(300);
    const NestedLoop::Guard nested; // events run meanwhile: no rebuild of the window (MainWindow::rebuildUi)
    QEventLoop loop;
    QTimer poll;
    poll.setInterval(50);
    QObject::connect(&poll, &QTimer::timeout, &loop, [&] {
        progress.setValue(state->done.load());
        if (progress.wasCanceled()) {
            state->cancel = true; // the worker stops after its file; its result is dropped with `state`
            loop.quit();
        } else if (state->finished.load()) {
            loop.quit();
        }
    });
    poll.start();
    loop.exec();
    if (progress.wasCanceled() || !state->finished.load()) return std::nullopt;
    QMutexLocker lock(&state->mutex);
    return state->times;
}

} // namespace

void MainWindow::insertSlideshow(const QStringList& pictures)
{
    if (pictures.isEmpty()) return;
    SlideshowDialog dialog(int(pictures.size()), this);
    if (dialog.exec() != QDialog::Accepted) return;
    const Slideshow::Options o = dialog.options();
    QStringList files;
    if (o.order == Slideshow::Order::Time) {
        const auto times = readCaptureTimes(pictures, this);
        if (!times) { // canceled: nothing inserted, and said so
            statusBar()->showMessage(T("Diashow abgebrochen – nichts eingefügt."), 5000);
            return;
        }
        files = Slideshow::orderedByTime(pictures, *times);
    } else {
        files = Slideshow::ordered(pictures, o.order);
    }
    const QVector<int> ids = m_editor->addSlideshow(files, m_timeline->view()->playhead(), m_editor->targetVideoTrack(), o);
    if (ids.isEmpty()) return;
    m_selection->set(QSet<int>(ids.begin(), ids.end()));
    statusBar()->showMessage(T("Diashow mit %1 Bildern eingefügt").arg(ids.size()), 5000);
}
