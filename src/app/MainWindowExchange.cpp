// SPDX-License-Identifier: AGPL-3.0-only
// MainWindow: timelines from and to other editors (File › Import/Export Timeline, like DaVinci) – FCP7 XML,
// OpenTimelineIO, EDL. The formats are in core/Interchange. And File › Collect project with media (core/ProjectCollect).
#include "app/MainWindow.h"
#include "core/NestedLoop.h"
#include "app/CollectDialog.h"
#include "app/ContactSheetDialog.h"
#include "app/TimelineExportDialog.h"

#include "core/ContactSheet.h"
#include "core/I18n.h"
#include "core/Interchange.h"
#include "core/Project.h"
#include "core/Timecode.h"
#include "core/TimelineOps.h"
#include "engine/Engine.h"
#include "engine/Snapshot.h"
#include "ui/BackgroundJobs.h"
#include "ui/MediaPool.h"

#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QApplication>
#include <QDesktopServices>
#include <QMessageBox>
#include <QProgressDialog>
#include <QPointer>
#include <QPushButton>
#include <QSaveFile>
#include <QSettings>
#include <QThreadPool>
#include <QTimer>
#include <QStatusBar>
#include <QUndoStack>
#include <QUrl>

namespace {

QString startDir(const QString& projectPath)
{
    return QSettings().value("interchange/dir", projectPath.isEmpty() ? QString() : QFileInfo(projectPath).absolutePath()).toString();
}

// At most `n` lines of a list, "…" for the rest
QString shortList(const QStringList& lines, int n = 8)
{
    QStringList shown = lines.mid(0, n);
    if (lines.size() > n) shown << "…";
    return "• " + shown.join("\n• ");
}

// What was not carried over: a message that does not block (the timeline is already there)
void showNotes(QWidget* parent, const QString& title, const QString& text)
{
    auto* box = new QMessageBox(QMessageBox::Information, title, text, QMessageBox::Ok, parent);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->open();
}

} // namespace

void MainWindow::importTimelineDialog()
{
    const QString path = QFileDialog::getOpenFileName(
        this, T("Timeline importieren"), startDir(m_projectPath),
        T("Timelines (*.xml *.otio *.edl);;Final Cut Pro 7 XML (*.xml);;OpenTimelineIO (*.otio);;EDL (*.edl);;Alle Dateien (*)"));
    if (path.isEmpty()) return;
    QSettings().setValue("interchange/dir", QFileInfo(path).absolutePath());
    importTimelineFile(path);
}

bool MainWindow::importTimelineFile(const QString& path)
{
    const QString title = T("Timeline importieren");
    const auto format = Interchange::formatOf(path);
    QFile file(path);
    if (!format || !file.open(QIODevice::ReadOnly)) {
        QMessageBox::warning(this, title, T("%1 kann nicht gelesen werden (erwartet: .xml, .otio oder .edl).").arg(QFileInfo(path).fileName()));
        return false;
    }
    Interchange::Sequence seq;
    try {
        seq = Interchange::read(file.readAll(), *format, m_project->format().rate); // EDL: the project's frame rate
    } catch (const Interchange::Error& e) {
        QMessageBox::warning(this, title, T("Die Datei konnte nicht gelesen werden:\n%1").arg(e.message));
        return false;
    }
    // Media: as written in the file, or by name next to the file; else the user shows the folder (like DaVinci's
    // "Relink media" when a timeline comes from another computer)
    QStringList folders{QFileInfo(path).absolutePath()};
    QHash<QString, QString> local;
    const QStringList media = Interchange::mediaFiles(seq);
    const auto resolve = [&] {
        for (const QString& m : media)
            if (!local.contains(m))
                if (const QString f = Interchange::findMedia(m, folders); !f.isEmpty()) local.insert(m, f);
    };
    resolve();
    if (local.size() < media.size()) {
        QStringList missing;
        for (const QString& m : media)
            if (!local.contains(m)) missing << QFileInfo(QString(m).replace('\\', '/')).fileName();
        const auto answer = QMessageBox::question(
            this, title,
            T("%1 von %2 Mediendateien wurden nicht gefunden:\n%3\n\nOrdner auswählen, in dem sie liegen?")
                .arg(missing.size()).arg(media.size()).arg(shortList(missing, 5)),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes);
        if (answer == QMessageBox::Yes) {
            const QString dir = QFileDialog::getExistingDirectory(this, T("Ordner mit den Mediendateien"), folders.first());
            if (!dir.isEmpty()) {
                folders << dir;
                resolve();
            }
        }
    }
    m_engine->pause();
    QUndoStack* undo = m_project->undoStack();
    undo->beginMacro(title);
    // An empty project takes the file's format (like opening the timeline in DaVinci); EDL has none
    if (!m_project->frameRateLocked() && *format != Interchange::Format::Edl) {
        ProjectFormat f = m_project->format();
        f.rate = seq.format.rate;
        if (seq.hasSize) {
            f.width = seq.format.width;
            f.height = seq.format.height;
        }
        if (f != m_project->format()) setProjectFormat(f);
    }
    QStringList files;
    for (const QString& f : local)
        if (!m_project->mediaInfo(f) && !files.contains(f)) files << f;
    if (!files.isEmpty()) m_mediaPool->importFiles(files);
    const Interchange::Imported imp = Interchange::addToProject(*m_project, seq, local, {}, &Engine::startTimecode);
    undo->endMacro();
    const QString done = T("Timeline „%1“ importiert (%2 Clips).").arg(imp.name, QString::number(imp.clips));
    if (imp.warnings.isEmpty()) statusBar()->showMessage(done, 5000);
    else showNotes(this, title, done + "\n\n" + T("Hinweise:") + "\n" + shortList(imp.warnings));
    return true;
}

void MainWindow::exportTimelineDialog()
{
    const QString title = T("Timeline exportieren");
    TimelineExportDialog dialog(m_project->sequenceName(m_project->currentSequence()), startDir(m_projectPath), this);
    if (dialog.exec() != QDialog::Accepted) return;
    const QString path = dialog.path();
    const Interchange::Format format = dialog.format();
    if (QFileInfo::exists(path)
        && QMessageBox::question(this, title, T("%1 gibt es schon. Ersetzen?").arg(QFileInfo(path).fileName()))
               != QMessageBox::Yes)
        return;
    Interchange::Sequence seq = Interchange::fromTimeline(*m_project);
    Interchange::applyStartTimecodes(seq, &Engine::startTimecode);
    QByteArray data;
    try {
        data = Interchange::write(seq, format);
    } catch (const Interchange::Error& e) { // EDL of a 100/120 fps timeline
        QMessageBox::warning(this, title, e.message);
        return;
    }
    QSaveFile out(path);
    if (!out.open(QIODevice::WriteOnly) || out.write(data) != data.size() || !out.commit()) {
        QMessageBox::warning(this, title, T("Datei konnte nicht gespeichert werden:\n%1").arg(path));
        return;
    }
    const QString done = T("Timeline exportiert: %1").arg(QFileInfo(path).fileName());
    if (seq.warnings.isEmpty()) statusBar()->showMessage(done, 5000);
    else showNotes(this, title, done + "\n\n" + T("Nicht übernommen:") + "\n" + shortList(seq.warnings));
}

void MainWindow::contactSheetDialog()
{
    const QString title = T("Kontaktbogen speichern");
    const Timeline& tl = m_project->timeline();
    const int end = TimelineOps::endFrame(tl);
    if (end <= 0) {
        QMessageBox::information(this, title, T("Die Timeline ist leer."));
        return;
    }
    // In/Out only when the range reaches the timeline (marks past its end gave no frames and no message)
    const bool hasInOut = tl.markIn >= 0 && tl.markOut > tl.markIn && tl.markIn < end;
    ContactSheetDialog dialog(m_project->sequenceName(m_project->currentSequence()), startDir(m_projectPath), hasInOut,
                              this);
    if (dialog.exec() != QDialog::Accepted) return;
    const int from = dialog.inOut() ? tl.markIn : 0;
    const int to = dialog.inOut() ? std::min(end, tl.markOut + 1) : end;
    const QVector<int> frames = ContactSheet::spread(from, to, std::min(dialog.count(), to - from));
    const ProjectFormat f = m_project->timelineFormat(); // the timeline's shape

    QProgressDialog progress(T("Bilder werden geholt…"), T("Abbrechen"), 0, int(frames.size()), this);
    const NestedLoop::Guard nested; // events run meanwhile: no rebuild of the window (MainWindow::rebuildUi)
    progress.setWindowModality(Qt::WindowModal);
    progress.setMinimumDuration(300);
    int failed = -1;
    // The picture as exported (compound clips, effects, grades)
    const QImage sheet = Snapshot::contactSheet(f, m_project->renderTimeline(), frames, dialog.tileWidth(),
                                                dialog.columns(), [&progress](int done) {
                                                    progress.setValue(done);
                                                    QApplication::processEvents();
                                                    return !progress.wasCanceled();
                                                }, &failed);
    if (sheet.isNull()) {
        if (failed >= 0)
            QMessageBox::warning(this, title, T("Bild %1 konnte nicht geholt werden.").arg(Timecode::format(failed, m_project->fps())));
        return;
    }
    const QString path = dialog.path();
    if (!sheet.save(path, nullptr, 90)) {
        QMessageBox::warning(this, title, T("Datei konnte nicht gespeichert werden:\n%1").arg(path));
        return;
    }
    QMessageBox box(QMessageBox::Information, title, T("Kontaktbogen gespeichert: %1").arg(QFileInfo(path).fileName()),
                    QMessageBox::Close, this);
    QPushButton* open = box.addButton(T("Öffnen"), QMessageBox::ActionRole);
    QPushButton* folder = box.addButton(T("Im Ordner zeigen"), QMessageBox::ActionRole);
    box.exec();
    if (box.clickedButton() == open) QDesktopServices::openUrl(QUrl::fromLocalFile(path));
    else if (box.clickedButton() == folder) QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(path).absolutePath()));
}

void MainWindow::collectProjectDialog()
{
    const QString title = T("Projekt mit Medien sammeln");
    if (m_collectJob) {
        statusBar()->showMessage(T("Es wird schon gesammelt (unten rechts)."), 5000);
        return;
    }
    // A copy of the project as it is now (unsaved changes included): the user goes on working meanwhile
    const ProjectData data = m_project->data();
    const QString name = m_projectPath.isEmpty() ? T("Projekt") : QFileInfo(m_projectPath).completeBaseName();
    const QString suggestion = T("%1 (gesammelt)").arg(name);
    CollectDialog dialog(data, suggestion, m_projectPath.isEmpty() ? QString() : QFileInfo(m_projectPath).absolutePath(), this);
    if (dialog.exec() != QDialog::Accepted) return;
    const QString out = dialog.path();
    const ProjectCollect::Options options = dialog.options();
    auto job = std::make_shared<CollectProgress>();
    m_collectJob = job;
    const QString id = QStringLiteral("collect");
    const QString shown = QFileInfo(out).fileName();
    // Progress and ✕ at the bottom right, updated a few times a second
    const auto report = [this, job, id, shown, out] {
        if (!m_backgroundJobs || m_collectJob != job) return;
        BackgroundJobs::Job j;
        const qint64 total = job->total.load();
        j.fraction = total > 0 ? double(job->done.load()) / double(total) : -1;
        j.text = j.fraction < 0 ? T("Sammeln – %1").arg(shown)
                                : T("Sammeln – %1 – %2 %").arg(shown).arg(int(j.fraction * 100));
        j.toolTip = T("Kopiert das Projekt mit allen Medien nach %1").arg(out);
        j.cancel = [job] { job->cancel = true; };
        m_backgroundJobs->setJob(id, j);
    };
    report();
    auto* tick = new QTimer(this);
    tick->setInterval(200);
    connect(tick, &QTimer::timeout, this, report);
    tick->start();
    QThreadPool::globalInstance()->start([guard = QPointer<MainWindow>(this), job, data, name, out, options,
                                          tick = QPointer<QTimer>(tick), title, id] {
        ProjectCollect::Result r;
        QString error, code;
        const bool ok = ProjectCollect::collect(data, name, out, options, &r, &error, &code, [job](qint64 done, qint64 total) {
            job->done = done;
            job->total = total;
            return !job->cancel.load();
        });
        QMetaObject::invokeMethod(qApp, [guard, job, ok, r, error, code, tick, title, id] {
            if (tick) tick->deleteLater();
            if (!guard || guard->m_collectJob != job) return;
            guard->m_collectJob.reset();
            BackgroundJobs* jobs = guard->m_backgroundJobs;
            if (!ok) {
                if (jobs) jobs->finishJob(id, code == "CANCELED" ? T("Sammeln abgebrochen") : T("Sammeln fehlgeschlagen"));
                if (code == "CANCELED")
                    guard->statusBar()->showMessage(T("Sammeln abgebrochen – es wurde nichts angelegt."), 8000);
                else {
                    // What happened in the user's language; the core's text (paths, the system's reason) as detail
                    const QString why =
                        code == "TOO_BIG"          ? T("Zu groß für eine ZIP-Datei – bitte in einen Ordner sammeln.")
                        : code == "TOO_MANY_FILES" ? T("Zu viele Dateien für eine ZIP-Datei (höchstens 65533) – bitte in "
                                                       "einen Ordner sammeln.")
                        : code == "READ_FAILED"    ? T("Eine Datei ließ sich nicht ganz lesen (Laufwerk getrennt oder "
                                                       "beschädigt?). Es wurde keine ZIP-Datei angelegt.")
                        : code == "WRITE_FAILED"   ? T("Dort lässt sich nicht schreiben (Platte voll oder keine Rechte?). "
                                                       "Es bleibt nichts davon liegen.")
                                                   : QString();
                    QMessageBox box(QMessageBox::Warning, title,
                                    T("Das Projekt konnte nicht gesammelt werden.") + (why.isEmpty() ? QString() : "\n\n" + why),
                                    QMessageBox::Ok, guard);
                    box.setDetailedText(error);
                    box.exec();
                }
                return;
            }
            const QString where = QFileInfo(r.path).fileName();
            if (jobs) jobs->finishJob(id, T("Gesammelt: %1").arg(where));
            // Only what went wrong opens a window; the fonts were said in the dialog already
            QStringList notes;
            if (!r.unreadable.isEmpty())
                notes << T("Nicht lesbar, nicht kopiert (das Projekt zeigt dort auf die alte Stelle):") + "\n"
                             + shortList(r.unreadable);
            if (!r.missing.isEmpty()) notes << T("Fehlten schon (offline):") + "\n" + shortList(r.missing);
            const QString done = T("%1 Dateien gesammelt in %2.").arg(r.copied).arg(QDir::toNativeSeparators(r.path));
            if (notes.isEmpty()) {
                // Short (the status bar shares its row with the page buttons): the folder's name, not its path
                guard->statusBar()->showMessage(T("%1 Dateien gesammelt in %2.").arg(r.copied).arg(QFileInfo(r.path).fileName()),
                                                15000);
                return;
            }
            if (!r.fonts.isEmpty())
                notes << T("Schriften – auf dem anderen Computer installieren, falls sie fehlen: %1").arg(r.fonts.join(", "));
            auto* box = new QMessageBox(QMessageBox::Information, title, done + "\n\n" + notes.join("\n\n"),
                                        QMessageBox::Close, guard);
            box->setAttribute(Qt::WA_DeleteOnClose);
            box->setObjectName("collect_done");
            QPushButton* show = box->addButton(T("Im Ordner zeigen"), QMessageBox::ActionRole);
            // The folder made (a ZIP: the folder it is in)
            const QString folder = QFileInfo(r.path).isDir() ? r.path : QFileInfo(r.path).absolutePath();
            QObject::connect(show, &QPushButton::clicked, box,
                             [folder] { QDesktopServices::openUrl(QUrl::fromLocalFile(folder)); });
            box->open();
        }, Qt::QueuedConnection);
    });
}
