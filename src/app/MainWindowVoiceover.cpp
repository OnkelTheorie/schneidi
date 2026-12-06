// SPDX-License-Identifier: AGPL-3.0-only
// MainWindow: voice-over recording (app/VoiceoverRecorder.h) - the recorder, its menu (input, pre-roll, offset), the
// mic buttons in the timeline's audio track headers (arm, right-click = input), the record button in the timeline's
// toolbar and in the Mixer, the growing take in the timeline, the sign in the viewer, Esc to stop
#include "app/MainWindow.h"
#include "app/InputBindings.h"
#include "app/VoiceoverRecorder.h"

#include "core/I18n.h"
#include "core/Project.h"
#include "core/Voiceover.h"
#include "engine/Engine.h"
#include "engine/audio/Capture.h"
#include "ui/MediaPool.h"
#include "ui/Mixer.h"
#include "ui/Viewer.h"
#include "ui/timeline/TimelinePanel.h"
#include "ui/timeline/TimelineView.h"

#include <QActionGroup>
#include <functional>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QInputDialog>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QShortcut>
#include <QStatusBar>
#include <QTimer>
#include <QUrl>
#if defined(Q_OS_ANDROID) && QT_CONFIG(permissions)
#include <QCoreApplication>
#include <QPermission>
#endif

namespace {

// The input devices (like the output): read when the menu opens, devices come and go. changed: after a choice
void fillInputMenu(QMenu* menu, const std::function<void()>& changed)
{
    menu->clear();
    auto* group = new QActionGroup(menu);
    const QVector<VoiceoverRecorder::InputChoice> choices = VoiceoverRecorder::inputChoices();
    const QString current = Voiceover::Settings::load().input; // after the choices: they may move an old Windows id
    for (int i = 0; i < choices.size(); ++i) {
        const VoiceoverRecorder::InputChoice& c = choices[i];
        QAction* a = menu->addAction(c.name);
        a->setCheckable(true);
        a->setChecked(c.id == current);
        group->addAction(a);
        const QString id = c.id;
        QObject::connect(a, &QAction::triggered, menu, [id, changed] {
            VoiceoverRecorder::setInput(id);
            if (changed) changed();
        });
        if (i == 0) menu->addSeparator(); // the system default above the devices
    }
}

} // namespace

void MainWindow::createVoiceover()
{
    m_voiceover = new VoiceoverRecorder(
        m_engine, m_project, m_editor, [this] { return m_projectPath; },
        [this](const QString& path) {
            if (!m_project->mediaInfo(path)) m_mediaPool->importFiles({path});
            return m_project->mediaInfo(path) != nullptr;
        },
        this);
    QTimer::singleShot(0, this, &MainWindow::offerCrashedTake); // after the window is up
}

void MainWindow::setupVoiceover()
{
    m_mixer->setRecorder(m_voiceover);
    // The timeline: mic buttons in the audio track headers, the growing take, the input level of the armed track
    TimelineView* view = m_timeline->view();
    connect(view, &TimelineView::armToggled, this, [this](int track) {
        m_voiceover->setArmedTrack(m_voiceover->armedTrack() == track ? -1 : track);
    });
    connect(view, &TimelineView::armMenuRequested, this, [this](int track, const QPoint& globalPos) {
        QMenu menu(this);
        QAction* arm = menu.addAction(T("Aufnahmebereit"));
        arm->setCheckable(true);
        arm->setChecked(m_voiceover->armedTrack() == track);
        arm->setEnabled(!m_voiceover->recording());
        connect(arm, &QAction::triggered, this, [this, track](bool on) { m_voiceover->setArmedTrack(on ? track : -1); });
        QMenu* input = menu.addMenu(T("Eingang wählen"));
        fillInputMenu(input, [this] { m_voiceover->inputChanged(); });
        menu.addAction(T("Aufnahmeordner öffnen"), this, [this] {
            const QString dir = Voiceover::folder(m_projectPath);
            QDir().mkpath(dir);
            QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
        });
        menu.exec(globalPos);
    });
    auto syncView = [this, view] { view->setVoiceoverState(m_voiceover->armedTrack(), m_voiceover->recording()); };
    connect(m_voiceover, &VoiceoverRecorder::armedChanged, m_ui, syncView);
    connect(m_voiceover, &VoiceoverRecorder::inputLevel, view, &TimelineView::setInputLevel);
    connect(m_voiceover, &VoiceoverRecorder::takeChanged, m_ui, [this, view] {
        if (m_voiceover->live()) view->setLiveTake(&m_voiceover->take(), m_voiceover->liveTrack());
    });
    connect(m_voiceover, &VoiceoverRecorder::recordingChanged, m_ui, [this, view, syncView](bool on) {
        syncView();
        if (!on) view->setLiveTake(nullptr, -1);
        if (m_voiceoverAction && !on) m_voiceoverAction->setChecked(false);
    });
    syncView();
    connect(m_mixer, &Mixer::recordRequested, this, [this] {
        if (!m_voiceover->recording()) toggleVoiceover();
    });
    connect(m_mixer, &Mixer::stopRequested, this, [this] {
        if (m_voiceover->recording()) toggleVoiceover();
    });
    // Esc ends the recording (Space and K too: they stop the playback it runs with)
    m_voiceoverEscape = new QShortcut(QKeySequence(Qt::Key_Escape), this, [this] {
        if (m_voiceover->recording()) toggleVoiceover();
    });
    m_voiceoverEscape->setEnabled(false);
    connect(m_voiceover, &VoiceoverRecorder::recordingChanged, m_ui, [this](bool on) {
        updateEscapeKeys(); // Esc ends the recording first
        if (on) statusBar()->showMessage(T("Voiceover: gleich …")); // the input opens, the timeline not yet heard
        else {
            m_viewer->setRecording(false);
            // Ended before it ran (stopped, cancelled, no input): "gleich …" does not stay (finished/failed say more)
            if (statusBar()->currentMessage() == T("Voiceover: gleich …")) statusBar()->clearMessage();
        }
    });
    // Red (viewer sign, toolbar mic, the take in the timeline) only once the take really runs
    connect(m_voiceover, &VoiceoverRecorder::liveChanged, m_ui, [this](bool on) {
        if (!on) return;
        m_viewer->setRecording(true);
        if (m_voiceoverAction) m_voiceoverAction->setChecked(true);
        statusBar()->showMessage(T("Voiceover: Aufnahme auf %1 läuft – Esc oder Leertaste beendet")
                                     .arg(trackShortName({TrackKind::Audio, m_voiceover->liveTrack()})));
    });
    // The input did not open (start() returned at once, the input opens on its own thread)
    connect(m_voiceover, &VoiceoverRecorder::failed, m_ui, [this](const QString& error) {
        QMessageBox::warning(this, T("Voiceover aufnehmen"), error);
    });
    connect(m_voiceover, &VoiceoverRecorder::finished, m_ui,
            [this](const QString& path, bool placed, const QString& error) {
                // Whenever a take replaced something, say so (and how to get it back)
                const int replaced = m_voiceover->replaced();
                if (placed && replaced > 0)
                    statusBar()->showMessage(replaced == 1 ? T("Aufnahme ersetzt 1 Clip – Strg+Z holt ihn zurück")
                                                           : T("Aufnahme ersetzt %1 Clips – Strg+Z holt sie zurück").arg(replaced),
                                             10000);
                else if (placed)
                    statusBar()->showMessage(T("Voiceover auf %1 gelegt: %2")
                                                 .arg(trackShortName({TrackKind::Audio, m_voiceover->placedTrack()}),
                                                      QFileInfo(path).fileName()),
                                             8000);
                else if (!error.isEmpty())
                    statusBar()->showMessage(T("Voiceover: %1").arg(error), 8000);
            });
}

void MainWindow::offerCrashedTake()
{
    const QString path = VoiceoverRecorder::runningTake();
    if (path.isEmpty()) return;
    // Not modal: the app is usable meanwhile (the project may still be loading or restoring its backup)
    auto* box = new QMessageBox(QMessageBox::Question, T("Aufnahme nach Absturz gefunden"),
                                T("Eine Voiceover-Aufnahme wurde nicht beendet: %1\nIn den Medienpool holen?")
                                    .arg(QDir::toNativeSeparators(path)),
                                QMessageBox::NoButton, this);
    box->setObjectName("voiceover_crashed_take");
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setModal(false);
    QPushButton* import = box->addButton(T("In den Medienpool"), QMessageBox::AcceptRole);
    box->addButton(T("Nein"), QMessageBox::RejectRole);
    connect(import, &QPushButton::clicked, this, [this, path] { m_mediaPool->importFiles({path}); });
    box->show();
}

void MainWindow::toggleVoiceover()
{
    if (!m_voiceover) return;
    if (m_voiceover->recording()) {
        m_voiceover->stop();
        return;
    }
#if defined(Q_OS_ANDROID) && QT_CONFIG(permissions)
    // Android: the microphone needs RECORD_AUDIO, granted at run time (declared in the manifest; without it the input
    // opens silent or not at all). Asked at every take until granted; granted -> the take starts, refused -> said why.
    // Refused once, Qt says Denied for the rest of the process, but Android asks again (only after "don't ask again"
    // or a second refusal it answers at once without a question): so Denied is asked too, like Undetermined.
    const QMicrophonePermission mic;
    if (qApp->checkPermission(mic) != Qt::PermissionStatus::Granted) {
        qApp->requestPermission(mic, this, [this](const QPermission& p) {
            if (p.status() == Qt::PermissionStatus::Granted) toggleVoiceover();
            else micRefused();
        });
        return;
    }
#endif
    QString error;
    if (!m_voiceover->start(&error)) QMessageBox::warning(this, T("Voiceover aufnehmen"), error);
}

void MainWindow::micRefused()
{
    QMessageBox::warning(this, T("Voiceover aufnehmen"),
                         T("schneidi darf das Mikrofon nicht benutzen, daher kann keine Aufnahme starten. Erlauben "
                           "lässt es sich in den Android-Einstellungen unter Apps › schneidi › Berechtigungen › "
                           "Mikrofon."));
}

void MainWindow::endVoiceover()
{
    if (m_voiceover && m_voiceover->recording()) m_voiceover->stop();
}

void MainWindow::buildVoiceoverActions(QMenu* play, QMenu* audioMenu)
{
    QMenu* inputMenu = audioMenu->addMenu(T("Eingabegerät (Voiceover)"));
    connect(inputMenu, &QMenu::aboutToShow, this, [this, inputMenu] {
        fillInputMenu(inputMenu, [this] {
            if (m_voiceover) m_voiceover->inputChanged();
        });
    });

    play->addSeparator();
    // Records onto the armed track (mic in its header), else the selected clips' audio track, else a new one; also
    // a button in the timeline's toolbar (red while recording)
    m_voiceoverAction = makeAction(play, "voiceover_record", T("Voiceover aufnehmen / beenden"), QKeySequence("Shift+R"),
                                   [this] {
                                       toggleVoiceover();
                                       m_voiceoverAction->setChecked(m_voiceover && m_voiceover->live());
                                   });
    m_voiceoverAction->setCheckable(true);
    m_voiceoverAction->setToolTip(T("Voiceover aufnehmen: auf der Spur mit dem Mikrofon (sonst der gewählten "
                                    "Tonspur oder einer neuen) ab dem Abspielkopf; die Timeline spielt mit"));
    m_timeline->addToolAction(m_voiceoverAction, TimelinePanel::Icon::Record);
    QMenu* options = play->addMenu(T("Voiceover-Optionen"));
    QMenu* preroll = options->addMenu(T("Vorlauf"));
    auto* prerollGroup = new QActionGroup(preroll);
    for (const int seconds : {0, 1, 2, 3, 5}) {
        QAction* a = preroll->addAction(seconds ? T("%1 s").arg(seconds) : T("Aus"));
        a->setCheckable(true);
        a->setData(seconds);
        prerollGroup->addAction(a);
        connect(a, &QAction::triggered, this, [seconds] {
            Voiceover::Settings s = Voiceover::Settings::load();
            s.prerollSeconds = seconds;
            s.save();
        });
    }
    connect(preroll, &QMenu::aboutToShow, this, [prerollGroup] {
        const int current = Voiceover::Settings::load().prerollSeconds;
        for (QAction* a : prerollGroup->actions()) a->setChecked(a->data().toInt() == current);
    });
    options->addAction(T("Latenz-Ausgleich…"), this, [this] {
        Voiceover::Settings s = Voiceover::Settings::load();
        bool ok = false;
        const int ms = QInputDialog::getInt(this, T("Latenz-Ausgleich"),
                                            T("Zusätzlich abziehen (ms; positiv = Stimme lag zu spät):"),
                                            s.offsetMs, -2000, 2000, 1, &ok);
        if (!ok) return;
        s.offsetMs = ms;
        s.save();
    });
    options->addAction(T("Aufnahmeordner öffnen"), this, [this] {
        const QString dir = Voiceover::folder(m_projectPath);
        QDir().mkpath(dir);
        QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
    });
}
