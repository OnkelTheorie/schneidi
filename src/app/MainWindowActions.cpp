// SPDX-License-Identifier: AGPL-3.0-only
// MainWindow: menus and actions.
#include "app/MainWindow.h"
#include "app/PrivacyNotice.h"

#include "ui/direct/DirectMaterial.h"
#include "ui/direct/DirectPage.h"
#include "ui/direct/DirectSuggestions.h"
#include "ui/studio/StudioPage.h"
#include "ui/studio/StudioTracks.h"
#include "app/AiChatPanel.h"
#include "app/BugReport.h"
#include "app/ExtensionsDialog.h"

#include "app/InputBindings.h"
#include "app/Theme.h"
#include "app/KeyBindingsDialog.h"
#include "app/KeyTrainer.h"
#include "app/ClipSpeedDialog.h"
#include "app/BrandKitDialog.h"
#include "app/DesignDialog.h"
#include "app/Log.h"
#include "app/NormalizeDialog.h"
#include "app/PasteAttributesDialog.h"
#include "app/ProxyCleanupDialog.h"
#include "core/Loudness.h"
#include "app/ProjectSettingsDialog.h"
#include "core/Editor.h"
#include "core/EffectRegistry.h"
#include "core/Keyframes.h"
#include "core/I18n.h"
#include "core/Timecode.h"
#include "core/Presets.h"
#include "core/Project.h"
#include "core/ProxyChoice.h"
#include "core/Selection.h"
#include "core/Subtitles.h"
#include "core/TimelineOps.h"
#include "engine/AudioAnalysis.h"
#include "engine/Engine.h"
#include "engine/GradedThumbs.h"
#include "engine/MediaCache.h"
#include "engine/ClipFormat.h"
#include "engine/ProxyCleanup.h"
#include "engine/ProxyManager.h"
#include "engine/RenderCache.h"
#include "engine/audio/Device.h"
#include "engine/CpuPath.h"
#include "engine/video/Hardware.h"
#include "ui/DeliverPanel.h"
#include "ui/RenderQueuePanel.h"
#include "engine/Exporter.h"
#include "engine/RenderQueue.h"
#include "ui/EffectsLibrary.h"
#include "ui/MediaStorage.h"
#include "ui/ColorPanel.h"
#include "ui/ScopesPanel.h"
#include "ui/TranscriptPanel.h"
#include "ui/Inspector.h"
#include "ui/Mixer.h"
#include "ui/MediaPool.h"
#include "ui/FrameView.h"
#include "ui/Viewer.h"
#include "ui/timeline/TimelinePanel.h"
#include "ui/timeline/TimelineView.h"
#include "ui/timeline/TimelineOptions.h"
#include "app/JklKeys.h"

#include <QAction>
#include <QActionGroup>
#include <climits>
#include <tuple>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QComboBox>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QTextEdit>
#include <QMouseEvent>
#include <QButtonGroup>
#include <QHBoxLayout>
#include <QLabel>
#include <QStackedWidget>
#include <QStatusBar>
#include <QToolButton>
#include <QVBoxLayout>
#include <QMenuBar>
#include <QSplitter>
#include <QDesktopServices>
#include <QUrl>
#include <QUndoStack>
#include <QLocale>
#include <QMenu>
#include <QProgressDialog>
#include <QCloseEvent>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFile>
#include <QLockFile>
#include <QSaveFile>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>
#include <QShortcut>
#include <QInputDialog>
#include <QStandardPaths>
#include <QTimer>

void MainWindow::updateStepTexts()
{
    using TimelineOptions::StepAction, TimelineOptions::stepActionText;
    const QVector<QPair<const char*, QString>> texts = {
        {"second_prev", stepActionText(StepAction::Back, TimelineOptions::bigStep())},
        {"second_next", stepActionText(StepAction::Forward, TimelineOptions::bigStep())},
        {"nudge_left_multi", stepActionText(StepAction::NudgeLeft, TimelineOptions::bigNudge())},
        {"nudge_right_multi", stepActionText(StepAction::NudgeRight, TimelineOptions::bigNudge())}};
    for (const auto& [id, text] : texts)
        if (QAction* a = InputBindings::instance().action(id)) a->setText(text);
    if (QAction* a = InputBindings::instance().action("add_transition")) a->setText(addTransitionText());
}

QString MainWindow::addTransitionText()
{
    const TransitionType type = TimelineOptions::transitionType();
    if (type == TransitionType::CrossDissolve) return T("Übergang hinzufügen (Überblendung)");
    return T("Übergang hinzufügen (%1)").arg(T(transitionTypeInfo(type).name));
}

QAction* MainWindow::makeAction(QMenu* menu, const QString& id, const QString& text, const QKeySequence& key,
                               const std::function<void()>& fn)
{
    auto* a = new QAction(text, this);
    // Category in the key bindings = main menu (submenus only serve the overview)
    QMenu* top = menu;
    while (auto* parent = qobject_cast<QMenu*>(top->parent())) top = parent;
    InputBindings::instance().registerAction(a, id, top->title().remove('&'), key);
    a->setShortcutContext(Qt::WindowShortcut);
    connect(a, &QAction::triggered, this, fn);
    menu->addAction(a);
    return a;
}

void MainWindow::buildActions()
{
    TimelineView* tv = m_timeline->view();

    // Bindings after DaVinci Resolve (defaults), overridable in keybindings.json
    QMenu* file = menuBar()->addMenu(T("&Datei"));
    makeAction(file, "project_new", T("Neues Projekt"), QKeySequence("Ctrl+N"), [this] { newProject(); });
    // Start templates (core/StartTemplates.h): built-in and own ones, built when the menu opens
    m_templateMenu = file->addMenu(T("Neues Projekt aus Startvorlage"));
    m_templateMenu->setObjectName("template_menu");
    m_templateMenu->setToolTipsVisible(true);
    connect(m_templateMenu, &QMenu::aboutToShow, this, &MainWindow::rebuildTemplateMenu);
    rebuildTemplateMenu();
    makeAction(file, "template_browser", T("Alle Vorlagen anzeigen…"), QKeySequence(), [this] { templateBrowser(); });
    makeAction(file, "project_open", T("Projekt öffnen…"), QKeySequence("Ctrl+O"), [this] { openProjectDialog(); });
    makeAction(file, "project_open_video", T("Video als Projekt öffnen…"), QKeySequence(), [this] { openMediaAsProjectDialog(); });
    m_recentMenu = file->addMenu(T("Zuletzt geöffnet"));
    m_recentMenu->setObjectName("recent_menu");
    // Files moved or deleted since the window was built: greyed out when the menu opens, not only at the start
    connect(m_recentMenu, &QMenu::aboutToShow, this, &MainWindow::rebuildRecentMenu);
    rebuildRecentMenu();
    makeAction(file, "project_save", T("Projekt speichern"), QKeySequence("Ctrl+S"), [this] { save(); });
    makeAction(file, "project_save_as", T("Projekt speichern unter…"), QKeySequence("Ctrl+Shift+S"), [this] { saveAs(); });
    makeAction(file, "template_save", T("Format und Spuren als Startvorlage speichern…"), QKeySequence(), [this] { saveStartTemplate(this); });
    makeAction(file, "content_template_save", T("Projekt als Vorlage mit Platzhaltern speichern…"), QKeySequence(), [this] { saveContentTemplate(); });
    makeAction(file, "project_backup_open", T("Sicherungskopie öffnen…"), QKeySequence(), [this] { openBackupDialog(); });
    makeAction(file, "project_collect", T("Projekt mit Medien sammeln…"), QKeySequence(), [this] { collectProjectDialog(); });
    file->addSeparator();
    makeAction(file, "import", T("Medien importieren…"), QKeySequence("Ctrl+I"), [this] { m_mediaPool->importDialog(); });
    // Moved files found again at any time, not only when opening (MainWindowRelink.cpp); enabled while some are missing
    m_findMissingAction = makeAction(file, "find_missing_media", T("Fehlende Medien suchen…"), QKeySequence(),
                                     [this] { findMissingMedia(); });
    m_findMissingAction->setEnabled(false);
    m_mediaPool->setFindMissingAction(m_findMissingAction);
    connect(file, &QMenu::aboutToShow, this, &MainWindow::updateFindMissingAction);
    connect(m_mediaPool, &MediaPool::contextMenuAboutToShow, this, &MainWindow::updateFindMissingAction);
    connect(m_project, &Project::mediaChanged, m_ui, [this] { updateFindMissingAction(); });
    makeAction(file, "new_bin", T("Neuer Ordner"), QKeySequence("Ctrl+Shift+N"), [this] { m_mediaPool->newBin(); });
    makeAction(file, "new_timeline", T("Neue Timeline"), QKeySequence("Ctrl+Alt+N"), [this] { m_mediaPool->newTimeline(); });
    makeAction(file, "import_subtitles", T("Untertitel importieren (SRT)…"), QKeySequence(), [this] { importSubtitlesDialog(); });
    makeAction(file, "export_subtitles", T("Untertitel exportieren (SRT/VTT)…"), QKeySequence(), [this] { exportSubtitlesDialog(); });
    // Like DaVinci File › Import/Export › Timeline: cuts from and for Premiere, DaVinci, Final Cut 7, Avid …
    makeAction(file, "import_timeline", T("Timeline importieren (XML, OTIO, EDL)…"), QKeySequence("Ctrl+Shift+I"),
               [this] { importTimelineDialog(); });
    makeAction(file, "export_timeline", T("Timeline exportieren (Premiere, DaVinci, EDL)…"), QKeySequence(), [this] { exportTimelineDialog(); });
    makeAction(file, "contact_sheet", T("Kontaktbogen speichern…"), QKeySequence(), [this] { contactSheetDialog(); });
    file->addSeparator();
    makeAction(file, "project_settings", T("Projekteinstellungen…"), QKeySequence("Shift+9"), [this] { projectSettingsDialog(); });
    makeAction(file, "stream_presets", T("Import-Vorgaben für Ton-Streams…"), QKeySequence(), [this] { streamPresetsDialog(); });
    makeAction(file, "watch_folders", T("Überwachte Ordner…"), QKeySequence(), [this] { watchFoldersDialog(); });
    // Settings of the app (all projects); on macOS the system puts it into the application menu
    makeAction(file, "settings", T("Einstellungen…"), QKeySequence("Ctrl+,"), [this] { settingsDialog(); })
        ->setMenuRole(QAction::PreferencesRole);
    file->addSeparator();
    makeAction(file, "quit", T("Beenden"), QKeySequence("Ctrl+Q"), [this] { close(); });

    QMenu* edit = menuBar()->addMenu(T("&Bearbeiten"));
    // The history in use when pressed (a tour sets the user's aside: Project::setHistoryAside)
    QAction* undoAct = makeAction(edit, "undo", T("Rückgängig"), QKeySequence("Ctrl+Z"), [this] { m_project->undoStack()->undo(); });
    QAction* redoAct = makeAction(edit, "redo", T("Wiederholen"), QKeySequence("Ctrl+Shift+Z"), [this] { m_project->undoStack()->redo(); });
    const auto followUndo = [this, undoAct, redoAct] {
        QUndoStack* u = m_project->undoStack();
        connect(u, &QUndoStack::canUndoChanged, undoAct, &QAction::setEnabled, Qt::UniqueConnection);
        connect(u, &QUndoStack::canRedoChanged, redoAct, &QAction::setEnabled, Qt::UniqueConnection);
        undoAct->setEnabled(u->canUndo());
        redoAct->setEnabled(u->canRedo());
    };
    followUndo();
    // followUndo() already set both from the history: a rebuild (language/design) keeps it, so no reset to off here
    connect(m_project, &Project::undoStackChanged, m_ui, followUndo);
    edit->addSeparator();
    // The Regie page shows no timeline: the keys that edit it do nothing there (its lists take their own Delete)
    const auto notOnDirect = [this] { return m_page != Page::Direct; };
    makeAction(edit, "cut", T("Ausschneiden"), QKeySequence("Ctrl+X"), [this, notOnDirect] {
        if (notOnDirect()) m_editor->cutSelection();
    });
    // On the Color page Ctrl+C/Ctrl+V copy and paste the grade, like DaVinci
    makeAction(edit, "copy", T("Kopieren"), QKeySequence("Ctrl+C"), [this] {
        if (m_page == Page::Color) colorPanel()->copyGrade();
        else m_editor->copySelection();
    });
    makeAction(edit, "paste", T("Einfügen am Abspielkopf"), QKeySequence("Ctrl+V"), [this, tv, notOnDirect] {
        if (!notOnDirect()) return;
        if (m_page == Page::Color) colorPanel()->pasteGrade();
        else m_editor->paste(tv->playhead(), true);
    });
    makeAction(edit, "paste_attributes", T("Attribute einfügen…"), QKeySequence("Alt+V"), [this] {
        const int targets = int(m_editor->editable(m_editor->clipIdsOf(m_selection->ids())).size());
        const int available = m_editor->pasteAttributesAvailable();
        if (!available || !targets) {
            QMessageBox::information(this, T("Attribute einfügen"),
                                     !available ? T("Erst einen Clip kopieren (Strg+C).")
                                                : T("Clips auswählen, auf die die Attribute übertragen werden sollen."));
            return;
        }
        PasteAttributesDialog dlg(available, m_editor->pasteAttributesSource(), targets, this);
        if (dlg.exec() == QDialog::Accepted) m_editor->pasteAttributes(dlg.attributes());
    });
    edit->addSeparator();
    // A gap picked in the timeline: every delete key closes it (DaVinci/Premiere habit), else the selection
    const auto gapOr = [this](void (Editor::*fn)()) {
        return [this, fn] {
            // No timeline on these pages: the graph / the Regie lists take their own Delete
            if (m_page == Page::Comp || m_page == Page::Direct) return;
            if (!m_timeline->view()->closeSelectedGap()) (m_editor->*fn)();
        };
    };
    makeAction(edit, "delete", T("Löschen (Lücke bleibt)"), QKeySequence(Qt::Key_Backspace), gapOr(&Editor::deleteSelection));
    makeAction(edit, "delete_alt", T("Löschen (Lücke bleibt, Zweitbelegung)"), QKeySequence(Qt::Key_Delete), gapOr(&Editor::deleteSelection));
    makeAction(edit, "ripple_delete", T("Löschen mit Nachrücken"), QKeySequence("Shift+Del"), gapOr(&Editor::rippleDeleteSelection));
    makeAction(edit, "ripple_delete_alt", T("Löschen mit Nachrücken (Zweitbelegung)"), QKeySequence("Shift+Backspace"),
               gapOr(&Editor::rippleDeleteSelection));
    edit->addSeparator();
    // Edits from the source Viewer like DaVinci (Edit → Insert/Overwrite/Replace/Place on Top …)
    using SE = Editor::SourceEditMode;
    makeAction(edit, "insert_clip", T("Am Abspielkopf einfügen"), QKeySequence(Qt::Key_F9), [this, notOnDirect] { if (notOnDirect()) sourceEdit(SE::Insert); });
    makeAction(edit, "overwrite_clip", T("Clip überschreiben"), QKeySequence(Qt::Key_F10), [this, notOnDirect] { if (notOnDirect()) sourceEdit(SE::Overwrite); });
    makeAction(edit, "replace_clip", T("Clip ersetzen"), QKeySequence(Qt::Key_F11), [this, notOnDirect] { if (notOnDirect()) sourceEdit(SE::Replace); });
    // Target tracks like DaVinci (Destination Controls): Alt+1…8 video, Ctrl+Alt+1…8 audio; also click on the track label
    QMenu* dest = edit->addMenu(T("Zielspur"));
    for (int i = 0; i < 8; ++i) {
        makeAction(dest, QString("target_video_%1").arg(i + 1), T("Video-Zielspur V%1").arg(i + 1),
                   QKeySequence(QString("Alt+%1").arg(i + 1)),
                   [this, i] { m_editor->setTargetTracks(i, m_editor->targetAudioTrack()); });
    }
    dest->addSeparator();
    for (int i = 0; i < 8; ++i) {
        makeAction(dest, QString("target_audio_%1").arg(i + 1), T("Audio-Zielspur A%1").arg(i + 1),
                   QKeySequence(QString("Ctrl+Alt+%1").arg(i + 1)),
                   [this, i] { m_editor->setTargetTracks(m_editor->targetVideoTrack(), i); });
    }
    makeAction(edit, "fit_to_fill", T("Auf Länge einpassen"), QKeySequence("Shift+F11"), [this, notOnDirect] { if (notOnDirect()) sourceEdit(SE::FitToFill); });
    makeAction(edit, "place_on_top", T("Am Abspielkopf auf freie Spur legen"), QKeySequence(Qt::Key_F12), [this, notOnDirect] { if (notOnDirect()) sourceEdit(SE::PlaceOnTop); });
    makeAction(edit, "ripple_overwrite", T("Überschreiben mit Nachrücken"), QKeySequence("Shift+F10"),
               [this, notOnDirect] { if (notOnDirect()) sourceEdit(SE::RippleOverwrite); });
    makeAction(edit, "append_at_end", T("Am Ende der Timeline anhängen"), QKeySequence("Shift+F12"),
               [this, notOnDirect] { if (notOnDirect()) sourceEdit(SE::AppendAtEnd); });
    edit->addSeparator();
    makeAction(edit, "select_all", T("Alles auswählen"), QKeySequence("Ctrl+A"), [this] { m_editor->selectAll(); });
    makeAction(edit, "deselect", T("Auswahl aufheben"), QKeySequence("Ctrl+Shift+A"), [this] { m_selection->clear(); });
    QMenu* selectMenu = edit->addMenu(T("Ab dem Abspielkopf auswählen"));
    makeAction(selectMenu, "select_forward", T("Clips ab dem Abspielkopf nach rechts (diese Spur)"), QKeySequence("Y"),
               [this, tv] { m_editor->selectFromPlayhead(tv->playhead(), true, false); });
    makeAction(selectMenu, "select_backward", T("Clips ab dem Abspielkopf nach links (diese Spur)"), QKeySequence("Ctrl+Y"),
               [this, tv] { m_editor->selectFromPlayhead(tv->playhead(), false, false); });
    makeAction(selectMenu, "select_forward_all", T("Clips ab dem Abspielkopf nach rechts (alle Spuren)"), QKeySequence("Alt+Y"),
               [this, tv] { m_editor->selectFromPlayhead(tv->playhead(), true, true); });
    makeAction(selectMenu, "select_backward_all", T("Clips ab dem Abspielkopf nach links (alle Spuren)"),
               QKeySequence("Ctrl+Alt+Y"), [this, tv] { m_editor->selectFromPlayhead(tv->playhead(), false, true); });
    edit->addSeparator();
    makeAction(edit, "edit_keybindings", T("Tastenbelegung…"), QKeySequence("Ctrl+Alt+K"), [this] {
        KeyBindingsDialog dlg(this);
        dlg.exec();
    });

    // Organized like DaVinci: the most frequent commands on top, the rest in submenus (otherwise the menu fills the screen).
    // Key bindings category stays "Timeline" (makeAction takes the topmost menu).
    QMenu* timeline = menuBar()->addMenu(T("&Timeline"));
    makeAction(timeline, "split", T("Clip am Abspielkopf teilen"), QKeySequence("Ctrl+B"),
               [this, tv, notOnDirect] { if (notOnDirect()) m_editor->splitAtPlayhead(tv->playhead()); });
    // The kind as chosen in Settings › Timeline (cross dissolve by default; the text names it, updateStepTexts)
    makeAction(timeline, "add_transition", addTransitionText(), QKeySequence("Ctrl+T"), [this, tv] {
        const std::optional<TransitionStyle> style = TimelineOptions::transitionStyle();
        const bool trim = !m_editor->transitionsLackingHandles(tv->playhead(), style).isEmpty()
                          && TimelineView::confirmTrimForTransition(this);
        m_editor->addTransitions(tv->playhead(), style, {}, trim);
    });
    makeAction(timeline, "add_title", T("Titel einfügen"), QKeySequence(), [this, tv] { m_editor->addTitle(tv->playhead()); });
    makeAction(timeline, "add_adjustment", T("Einstellungsebene einfügen"), QKeySequence(),
               [this, tv] { m_editor->addAdjustment(tv->playhead()); });
    // In the source viewer M sets a source marker (multicam sync by marker), like DaVinci
    makeAction(timeline, "add_marker", T("Marker setzen/entfernen"), QKeySequence("M"), [this, tv] {
        if (sourceActive()) m_editor->toggleSourceMarker(m_engine->sourcePath(), m_engine->position());
        else m_editor->toggleMarker(tv->playhead());
    });
    timeline->addSeparator();
    QMenu* toolsMenu = timeline->addMenu(T("Werkzeuge"));
    // On the Studio page A and P pick its tools (Auswahl / Stift) - the same actions, so a changed key binding follows
    makeAction(toolsMenu, "tool_select", T("Auswahl-Werkzeug"), QKeySequence("A"), [this, tv] {
        if (m_page == Page::Studio && m_studioPage) m_studioPage->tracks()->setTool(StudioTracks::Tool::Select);
        else tv->setTool(TimelineView::Tool::Select);
    });
    makeAction(toolsMenu, "tool_trim", T("Trim-Modus"), QKeySequence("T"), [tv] { tv->setTool(TimelineView::Tool::Trim); });
    // No default keys: Y and U (Premiere's) select from the playhead and switch the edit point side here
    makeAction(toolsMenu, "tool_slip", T("Inhalt-Werkzeug"), QKeySequence(), [tv] { tv->setTool(TimelineView::Tool::Slip); });
    makeAction(toolsMenu, "tool_slide", T("Gleiten-Werkzeug"), QKeySequence(), [tv] { tv->setTool(TimelineView::Tool::Slide); });
    makeAction(toolsMenu, "tool_blade", T("Klingen-Werkzeug"), QKeySequence("B"), [tv] { tv->setTool(TimelineView::Tool::Blade); });
    // Paint in the viewer (0.22): strokes become a drawing clip on a track above the picture
    m_drawAction = makeAction(toolsMenu, "tool_draw", T("Malen"), QKeySequence("P"), [this] {
        if (m_page == Page::Studio && m_studioPage) {
            // The Studio page has no picture to paint on: its pen (volume) instead; painting stays as it was (the
            // trigger flipped the check)
            const QSignalBlocker b(m_drawAction);
            m_drawAction->setChecked(!m_drawAction->isChecked());
            m_studioPage->tracks()->setTool(StudioTracks::Tool::Pen);
            return;
        }
        setDrawTool(m_drawAction->isChecked());
    });
    m_drawAction->setCheckable(true);
    // The Effects Library's "Malen" entry names the key (it follows a changed key binding)
    const auto drawKey = [this] { m_effects->setDrawShortcut(m_drawAction->shortcut()); };
    drawKey();
    connect(m_drawAction, &QAction::changed, this, drawKey);
    // Esc while typing in a field (the Inspector's numbers, a title's text) is the field's: it cancels/leaves the edit
    // and painting goes on; only Esc elsewhere ends painting. The window shortcut takes the key before the field sees it
    m_drawEscape = new QShortcut(QKeySequence(Qt::Key_Escape), this, [this] {
        if (escapeToFocusedField()) return;
        setDrawTool(false);
    });
    m_drawEscape->setEnabled(false); // only while painting (updateEscapeKeys)
    makeAction(toolsMenu, "snapping", T("Einrasten an/aus"), QKeySequence("N"), [tv] { tv->setSnapping(!tv->snapping()); });
    // The magnetic main track (core/MainTrack.h): Shift+N beside snapping (N); no preset uses it
    m_magneticAction = makeAction(toolsMenu, "magnetic_main", T("Lücken automatisch schließen (Spur 1)"), QKeySequence("Shift+N"),
                                  [this] { setMagneticMainByUser(m_magneticAction->isChecked()); });
    m_magneticAction->setCheckable(true);
    m_magneticAction->setToolTip(T("Lücken automatisch schließen (Spur 1, Shift+N): Clips auf V1 liegen ohne Lücken "
                                   "hintereinander. Löschen, Kürzen und Verschieben lassen die folgenden Clips "
                                   "nachrücken, Einfügen schiebt sie nach rechts statt zu überschreiben. Verknüpfter "
                                   "Ton geht mit."));
    m_magneticAction->setChecked(tv->magneticMain());
    m_timeline->addToolAction(m_magneticAction, TimelinePanel::Icon::MainTrack);
    auto* linked = makeAction(toolsMenu, "linked_selection", T("Verknüpfte Auswahl"), QKeySequence("Ctrl+Shift+L"), [] {});
    linked->setCheckable(true);
    linked->setToolTip(T("Verknüpfte Auswahl (Strg+Shift+L): an = Video und Ton eines Clips bewegen sich zusammen, "
                         "aus = einzeln auswählen, verschieben und trimmen"));
    linked->setChecked(QSettings().value("edit/linkedSelection", true).toBool());
    m_editor->setLinkedSelection(linked->isChecked());
    connect(linked, &QAction::toggled, this, [this](bool on) {
        m_editor->setLinkedSelection(on);
        if (!m_autosaveDisabled) QSettings().setValue("edit/linkedSelection", on);
    });
    m_timeline->addToolAction(linked, TimelinePanel::Icon::Link);
    // Sticky, default off (the sound comes along unless the user leaves it out); the Media Pool keeps the sound
    auto* noSound = makeAction(toolsMenu, "leave_out_sound", T("Ton beim Einfügen weglassen"), QKeySequence(), [] {});
    noSound->setCheckable(true);
    noSound->setToolTip(T("An: Clips mit Bild kommen ohne ihren Ton in die Timeline (Ziehen, Einfügen, F9–F12). "
                          "Einmalig: beim Ziehen Shift = nur Bild, Strg = nur Ton"));
    noSound->setChecked(QSettings().value("edit/leaveOutSound", false).toBool());
    m_editor->setLeaveOutSound(noSound->isChecked());
    connect(noSound, &QAction::toggled, this, [this](bool on) {
        m_editor->setLeaveOutSound(on);
        if (!m_autosaveDisabled) QSettings().setValue("edit/leaveOutSound", on);
        m_timeline->view()->update(); // the drop preview
    });
    m_mediaPool->setLeaveOutSoundAction(noSound);
    auto* splitTracks = makeAction(toolsMenu, "split_on_tracks", T("Teilen auf ganzer Spur der Auswahl"), QKeySequence(), [] {});
    splitTracks->setCheckable(true);
    splitTracks->setToolTip(T("An: Strg+B/Maustaste teilt auch den Nachbarclip auf der Spur des ausgewählten Clips. "
                            "Aus: nur ausgewählte Clips."));
    splitTracks->setChecked(QSettings().value("edit/splitOnSelectedTracks", true).toBool());
    m_editor->setSplitOnSelectedTracks(splitTracks->isChecked());
    connect(splitTracks, &QAction::toggled, this, [this](bool on) {
        m_editor->setSplitOnSelectedTracks(on);
        QSettings().setValue("edit/splitOnSelectedTracks", on);
    });
    QMenu* trimMenu = timeline->addMenu(T("Teilen, Trimmen und Verschieben"));
    // Second keys every keyboard layout can type: Shift+[ / Shift+] and Ctrl+\ need AltGr on German, French, Nordic
    // and most other layouts (InputBindings::secondKeysAdded() gives them to older key files too)
    const auto secondKey = [](QAction* a, const QKeySequence& key2) {
        InputBindings& b = InputBindings::instance();
        for (const InputBindings::Entry& e : b.entries())
            if (e.action == a) {
                const InputBindings::Entry entry = e;
                b.registerAction(a, entry.id, entry.category, entry.defaultKey, entry.scope, key2);
                return;
            }
    };
    secondKey(makeAction(trimMenu, "split_alt", T("Clip teilen (alternativ)"), QKeySequence("Ctrl+\\"),
                         [this, tv, notOnDirect] { if (notOnDirect()) m_editor->splitAtPlayhead(tv->playhead()); }),
              QKeySequence("Shift+B"));
    secondKey(makeAction(trimMenu, "trim_start", T("Anfang bis zum Abspielkopf trimmen"), QKeySequence("Shift+["),
                         [this, tv, notOnDirect] {
                             if (notOnDirect()) m_editor->trimToPlayhead(TimelineOps::Edge::Start, tv->playhead());
                         }),
              QKeySequence("Shift+Q"));
    secondKey(makeAction(trimMenu, "trim_end", T("Ende bis zum Abspielkopf trimmen"), QKeySequence("Shift+]"),
                         [this, tv, notOnDirect] {
                             if (notOnDirect()) m_editor->trimToPlayhead(TimelineOps::Edge::End, tv->playhead());
                         }),
              QKeySequence("Shift+W"));
    // Selected edit point (V): , and . trim it. Otherwise trim mode and slip tool: slip the selection (like DaVinci),
    // slide tool: slide it, otherwise move
    makeAction(trimMenu, "select_edit_point", T("Nächsten Schnittpunkt auswählen"), QKeySequence("V"),
               [this, tv] { m_editor->selectNearestEditPoint(tv->playhead()); });
    makeAction(trimMenu, "edit_point_type", T("Schnittpunkt-Seite wechseln"), QKeySequence("U"),
               [this] { m_editor->cycleEditPointSide(); });
    auto nudge = [this, tv, notOnDirect](int frames) {
        if (!notOnDirect()) return;
        using Tool = TimelineView::Tool;
        if (m_editor->nudgeEditPoint(frames, tv->tool() == Tool::Trim)) return;
        if (tv->tool() == Tool::Trim || tv->tool() == Tool::Slip) m_editor->slipSelection(frames);
        else if (tv->tool() == Tool::Slide) m_editor->slideSelection(frames);
        else m_editor->nudgeSelection(frames);
    };
    makeAction(trimMenu, "nudge_left", T("1 Frame nach links schieben"), QKeySequence(","), [nudge] { nudge(-1); });
    makeAction(trimMenu, "nudge_right", T("1 Frame nach rechts schieben"), QKeySequence("."), [nudge] { nudge(1); });
    // The big nudge: 5 frames or the user's size (Settings › Timeline; the texts follow it, updateStepTexts)
    using TimelineOptions::StepAction, TimelineOptions::stepActionText;
    makeAction(trimMenu, "nudge_left_multi", stepActionText(StepAction::NudgeLeft, TimelineOptions::bigNudge()),
               QKeySequence("Shift+,"),
               [this, nudge] { nudge(-TimelineOptions::stepFrames(TimelineOptions::bigNudge(), m_project->fps())); });
    makeAction(trimMenu, "nudge_right_multi", stepActionText(StepAction::NudgeRight, TimelineOptions::bigNudge()),
               QKeySequence("Shift+."),
               [this, nudge] { nudge(TimelineOptions::stepFrames(TimelineOptions::bigNudge(), m_project->fps())); });
    QMenu* clipMenu = timeline->addMenu(T("Clip"));
    makeAction(clipMenu, "toggle_enabled", T("Clip aktivieren/deaktivieren"), QKeySequence("D"),
               [this] { m_editor->toggleSelectionEnabled(); });
    makeAction(clipMenu, "clip_speed", T("Clip-Geschwindigkeit ändern…"), QKeySequence("Ctrl+R"), [this] { clipSpeedDialog(); });
    makeAction(clipMenu, "clip_speed_reset", T("Geschwindigkeit zurücksetzen"), QKeySequence("Ctrl+Alt+R"), [this] {
        m_editor->setClipSpeed(m_editor->selection()->ids().values().toVector(), {}, true);
    });
    // Retime controls like DaVinci (Retime Controls): speed per section, speed points on the clip
    auto* retime = makeAction(clipMenu, "retime_controls", T("Retime-Steuerung"), QKeySequence("Ctrl+Shift+R"), [this] {
        const QVector<int> ids = m_editor->clipIdsOf(m_selection->ids());
        TimelineView* tv = m_timeline->view();
        const bool on = std::none_of(ids.begin(), ids.end(), [tv](int id) { return tv->retimeControlsShown(id); });
        tv->setRetimeControls(ids, on);
    });
    retime->setCheckable(true);
    // Curve editor like DaVinci (curve icon in the clip): keyframe curve under the selected clips
    auto* curves = makeAction(clipMenu, "curve_editor", T("Kurven-Editor"), QKeySequence("Shift+C"), [this] {
        const QVector<int> ids = m_editor->clipIdsOf(m_selection->ids());
        TimelineView* tv = m_timeline->view();
        const bool on = std::none_of(ids.begin(), ids.end(), [tv](int id) { return tv->curveEditorShown(id); });
        tv->setCurveEditor(ids, on);
        if (on && std::none_of(ids.begin(), ids.end(), [tv](int id) { return tv->curveEditorShown(id); }))
            QApplication::beep(); // no keyframes
    });
    curves->setCheckable(true);
    makeAction(clipMenu, "speed_point_add", T("Speed-Punkt hinzufügen"), QKeySequence(), [this] {
        // at the playhead position in the selected clips (resp. the video clip below), show the controls
        const int frame = m_timeline->view()->playhead();
        QVector<int> ids = m_editor->clipIdsOf(m_selection->ids());
        if (ids.isEmpty())
            for (const Track& t : m_project->timeline().video)
                for (const Clip& c : t.clips)
                    if (c.start < frame && frame < c.end()) ids << c.id;
        // A kill feed copy gets the point with its clip (Editor::editRamp); on its own first it took the link's
        // turn and the clip stayed without one
        for (int k : m_editor->followingCopies(ids)) ids.removeAll(k);
        QSet<int> done;
        for (int id : ids) {
            const Clip* c = TimelineOps::findClip(m_project->timeline(), id);
            if (!c || done.contains(c->linkId ? -c->linkId : id) || !m_editor->canRetime(id)) continue;
            if (!(c->start < frame && frame < c->end())) continue;
            done.insert(c->linkId ? -c->linkId : id);
            m_editor->addSpeedPoint(id, frame);
            m_timeline->view()->setRetimeControls({id}, true);
        }
        if (done.isEmpty()) QApplication::beep();
    });
    // Template placeholders (core/TemplateFill.h): mark (rules in the Inspector), remove, check
    makeAction(clipMenu, "slot_mark", T("Als Platzhalter markieren…"), QKeySequence(), [this] { markPlaceholder(); });
    makeAction(clipMenu, "slot_remove", T("Platzhalter entfernen"), QKeySequence(), [this] { removePlaceholders(); });
    makeAction(clipMenu, "slot_check", T("Felder prüfen…"), QKeySequence(), [this] { checkPlaceholders(); });
    makeAction(clipMenu, "normalize_audio", T("Audiopegel normalisieren…"), QKeySequence(), [this] { normalizeAudioDialog(); });
    makeAction(clipMenu, "audio_ducking", T("Musik absenken…"), QKeySequence(), [this] { duckingDialog(); });
    makeAction(clipMenu, "stream_presets_learn", T("Spur-Einstellungen merken"), QKeySequence(), [this] { rememberStreamSettings(); });
    makeAction(clipMenu, "save_effect_preset", T("Effekte als Preset speichern…"), QKeySequence(),
               [this] { saveEffectPreset(); });
    makeAction(clipMenu, "link_clips", T("Clips verknüpfen/trennen"), QKeySequence("Ctrl+Alt+L"),
               [this] { m_editor->toggleLinkSelection(); });
    // Clip groups (any clips of any tracks): a click selects the group, Alt-click one clip of it
    QAction* groupClips = makeAction(clipMenu, "group_clips", T("Clips gruppieren"), QKeySequence("Ctrl+G"),
                                     [this] { m_editor->groupSelection(); });
    QAction* ungroupClips = makeAction(clipMenu, "ungroup_clips", T("Gruppierung aufheben"), QKeySequence("Ctrl+Shift+G"),
                                       [this] { m_editor->ungroupSelection(); });
    // A name for the selection's group (shown in its tooltip, the Inspector and `info`); empty = "Gruppe N" again
    QAction* renameGroup = makeAction(clipMenu, "rename_group", T("Gruppe umbenennen…"), QKeySequence(), [this] {
        const int g = m_editor->selectionGroup();
        if (!g) return;
        QInputDialog dialog(this);
        dialog.setWindowTitle(T("Gruppe umbenennen"));
        // Wide enough for its title in the window frame (else "Gruppe ...enennen")
        dialog.setMinimumWidth(dialog.fontMetrics().horizontalAdvance(dialog.windowTitle()) * 2 + 160);
        dialog.setLabelText(T("Name der Gruppe (leer: „%1“):").arg(T("Gruppe %1").arg(g)));
        dialog.setTextValue(m_editor->project()->timeline().groupNames.value(g));
        if (auto* line = dialog.findChild<QLineEdit*>()) line->setMaxLength(Editor::kGroupNameMax);
        if (dialog.exec() == QDialog::Accepted) m_editor->renameGroup(g, dialog.textValue());
    });
    // Greyed out only while the menu shows (the keys stay live: they check the selection themselves)
    connect(clipMenu, &QMenu::aboutToShow, this, [this, groupClips, ungroupClips, renameGroup] {
        groupClips->setEnabled(m_editor->canGroupSelection());
        ungroupClips->setEnabled(m_editor->selectionHasGroup());
        renameGroup->setEnabled(m_editor->selectionGroup() != 0);
    });
    connect(clipMenu, &QMenu::aboutToHide, this, [groupClips, ungroupClips, renameGroup] {
        groupClips->setEnabled(true);
        ungroupClips->setEnabled(true);
        renameGroup->setEnabled(true);
    });
    // Like DaVinci "Render Cache Clip Output": preview plays the pre-rendered clip output (Playback > Render Cache)
    auto* cacheClip = makeAction(clipMenu, "render_cache_clip", T("Render-Cache Clip-Ausgabe"), QKeySequence(),
                                 [this] { m_editor->toggleSelectionRenderCache(); });
    cacheClip->setCheckable(true);
    connect(clipMenu, &QMenu::aboutToShow, this, [this, retime] {
        const QVector<int> ids = m_editor->clipIdsOf(m_selection->ids());
        TimelineView* tv = m_timeline->view();
        retime->setEnabled(std::any_of(ids.begin(), ids.end(), [this](int id) { return m_editor->canRetime(id); }));
        retime->setChecked(std::any_of(ids.begin(), ids.end(), [tv](int id) { return tv->retimeControlsShown(id); }));
    });
    connect(clipMenu, &QMenu::aboutToShow, this, [this, cacheClip] {
        const int state = m_editor->selectionRenderCacheState();
        cacheClip->setEnabled(state >= 0);
        cacheClip->setChecked(state == 1);
    });
    makeAction(clipMenu, "auto_reframe", T("Auto-Reframe"), QKeySequence(), [this] { autoReframe(); });
    makeAction(clipMenu, "scene_detect", T("Szenen erkennen…"), QKeySequence(), [this] { detectScenesOfSelection(); });
    makeAction(clipMenu, "blur_names", T("Namen verwischen…"), QKeySequence(), [this] { blurNames(); });
    makeAction(clipMenu, "crop_bars", T("Schwarze Balken wegschneiden"), QKeySequence(), [this] { cropBlackBars(); });
    QAction* stretched = makeAction(clipMenu, "stretched_43", T("Gestrecktes 4:3 entzerren"), QKeySequence(), [] {});
    stretched->setCheckable(true);
    connect(stretched, &QAction::triggered, this, [this](bool on) { setStretched43(on); });
    connect(clipMenu, &QMenu::aboutToShow, this, [this, stretched] {
        const QVector<int> ids = m_editor->reframeTargets(m_editor->clipIdsOf(m_selection->ids()));
        stretched->setEnabled(!ids.isEmpty());
        stretched->setChecked(!ids.isEmpty() && std::all_of(ids.begin(), ids.end(), [this](int id) {
            const Clip* c = TimelineOps::findClip(m_project->timeline(), id);
            return c && c->pictureAspect > 0;
        }));
    });
    // Auto-Reframe of game footage: its kill feed as a second picture at the top (Reframe::KeepChoice)
    QAction* keepFeed = makeAction(clipMenu, "reframe_keep_killfeed", T("Auto-Reframe: Killfeed oben behalten"),
                                   QKeySequence(), [] {});
    keepFeed->setCheckable(true);
    keepFeed->setChecked(QSettings().value(QStringLiteral("reframe/keepKillFeed"), true).toBool());
    connect(keepFeed, &QAction::toggled, this,
            [](bool on) { QSettings().setValue(QStringLiteral("reframe/keepKillFeed"), on); });
    // A song cut to a length on its phrases (op fit_music): timeline, In/Out range or a number
    makeAction(clipMenu, "fit_music", T("Musik auf Länge…"), QKeySequence(), [this] { fitMusicDialog(); });
    // Compositing graph of a clip on the Comp page (0.19)
    makeAction(clipMenu, "comp_open", T("In Compositing öffnen"), QKeySequence(), [this] { openCompForSelection(); });
    makeAction(clipMenu, "comp_from", T("Compositing aus Auswahl"), QKeySequence(), [this] { compFromSelection(); });
    QMenu* compoundMenu = timeline->addMenu(T("Verbundclip"));
    makeAction(compoundMenu, "compound_create", T("Neuer Verbundclip…"), QKeySequence(), [this] { createCompoundClip(); });
    makeAction(compoundMenu, "compound_open", T("Verbundclip in Timeline öffnen"), QKeySequence(),
               [this] { openSelectedCompound(); });
    makeAction(compoundMenu, "compound_decompose", T("Verbundclip auflösen"), QKeySequence(), [this] {
        m_editor->decomposeCompoundClips(m_editor->clipIdsOf(m_selection->ids()));
    });
    makeAction(compoundMenu, "timeline_back", T("Zurück zur übergeordneten Timeline"), QKeySequence(),
               [this] { m_timeline->back(); });
    buildMulticamActions(timeline);
    QMenu* subtitleMenu = timeline->addMenu(T("Untertitel"));
    makeAction(subtitleMenu, "add_subtitle", T("Untertitel hinzufügen"), QKeySequence(), [this, tv] {
        if (const int id = m_editor->addSubtitle(tv->playhead())) {
            m_inspectorToggle->setChecked(true);
            m_inspector->editSubtitle(id);
        }
    });
    makeAction(subtitleMenu, "add_subtitle_track", T("Untertitelspur hinzufügen"), QKeySequence(),
               [this] { m_editor->addSubtitleTrack(); });
    makeAction(subtitleMenu, "transcribe_subtitles", T("Untertitel aus Audio erzeugen…"), QKeySequence(),
               [this] { transcribeDialog(); });
    // Existing subtitles (older projects, imported SRT) split into short cues for TikTok/Shorts or back to 1-2 lines
    QMenu* resplitMenu = subtitleMenu->addMenu(T("Untertitel neu aufteilen"));
    makeAction(resplitMenu, "resplit_subtitles_normal", T("Normal (1–2 Zeilen)"), QKeySequence(),
               [this] { resplitSubtitles(Subtitles::CueLength::Normal); });
    makeAction(resplitMenu, "resplit_subtitles_short", T("Kurz (eine Zeile, für TikTok/Shorts)"), QKeySequence(),
               [this] { resplitSubtitles(Subtitles::CueLength::Short); });
    makeAction(resplitMenu, "resplit_subtitles_very_short", T("Sehr kurz (2–3 Wörter)"), QKeySequence(),
               [this] { resplitSubtitles(Subtitles::CueLength::VeryShort); });
    QMenu* markMenu = timeline->addMenu(T("In/Out und Marker"));
    // In/Out like DaVinci: if the Viewer shows the source, they apply to the source clip (remembered per Media Pool clip)
    auto markIn = [this, tv](int frame) {
        if (sourceActive()) m_editor->setSourceMarkIn(m_engine->sourcePath(), frame < 0 ? -1 : m_engine->position());
        else m_editor->setMarkIn(frame < 0 ? -1 : tv->playhead());
    };
    auto markOut = [this, tv](int frame) {
        if (sourceActive()) m_editor->setSourceMarkOut(m_engine->sourcePath(), frame < 0 ? -1 : m_engine->position());
        else m_editor->setMarkOut(frame < 0 ? -1 : tv->playhead());
    };
    auto gotoMark = [this](bool in) {
        if (sourceActive()) {
            const MediaInfo* m = m_editor->sourceMedia(m_engine->sourcePath());
            const int f = in ? m->markIn : m->markOut;
            if (f < 0) return;
            PlayheadMove::jump(m_engine, PlayheadMove::Source::Key, [this, f] { m_engine->seek(f); });
            return;
        }
        keyJump(in ? m_project->timeline().markIn : m_project->timeline().markOut);
    };
    makeAction(markMenu, "mark_in", T("In-Punkt setzen"), QKeySequence("I"), [markIn] { markIn(0); });
    makeAction(markMenu, "mark_out", T("Out-Punkt setzen"), QKeySequence("O"), [markOut] { markOut(0); });
    makeAction(markMenu, "clear_in", T("In-Punkt entfernen"), QKeySequence("Alt+I"), [markIn] { markIn(-1); });
    makeAction(markMenu, "clear_out", T("Out-Punkt entfernen"), QKeySequence("Alt+O"), [markOut] { markOut(-1); });
    makeAction(markMenu, "clear_in_out", T("In und Out entfernen"), QKeySequence("Alt+X"), [this] {
        if (sourceActive()) m_editor->clearSourceMarks(m_engine->sourcePath());
        else m_editor->clearMarks();
    });
    makeAction(markMenu, "goto_in", T("Zum In-Punkt"), QKeySequence("Shift+I"), [gotoMark] { gotoMark(true); });
    makeAction(markMenu, "goto_out", T("Zum Out-Punkt"), QKeySequence("Shift+O"), [gotoMark] { gotoMark(false); });
    makeAction(markMenu, "marker_prev", T("Vorheriger Marker"), QKeySequence("Shift+Up"), [this] { jumpToMarker(-1); });
    makeAction(markMenu, "marker_next", T("Nächster Marker"), QKeySequence("Shift+Down"), [this] { jumpToMarker(1); });
    // Timeline view: show/hide clip names/duration (saved), zoom
    QMenu* viewOpts = timeline->addMenu(T("Timeline-Ansicht"));
    auto addViewOption = [this, viewOpts](const QString& id, const QString& text, const QString& key, bool def,
                                          std::function<void(bool)> apply) {
        auto* a = makeAction(viewOpts, id, text, QKeySequence(), [] {});
        a->setCheckable(true);
        a->setChecked(QSettings().value(key, def).toBool());
        apply(a->isChecked());
        connect(a, &QAction::toggled, this, [this, key, apply](bool on) {
            apply(on);
            if (!m_autosaveDisabled) QSettings().setValue(key, on);
        });
    };
    addViewOption("show_clip_names", T("Clipnamen anzeigen"), "timeline/showClipNames", true,
                  [tv](bool on) { tv->setShowClipNames(on); });
    addViewOption("show_clip_durations", T("Clipdauer anzeigen"), "timeline/showClipDurations", false,
                  [tv](bool on) { tv->setShowClipDurations(on); });
    // Filmstrip with each clip's Color page grade (engine/GradedThumbs); off = the source pictures
    addViewOption("show_graded_thumbnails", T("Farbkorrektur in Miniaturen anzeigen"), "timeline/gradedThumbnails", true,
                  [tv](bool on) {
                      GradedThumbs::setEnabled(on);
                      tv->update();
                  });
    // Overview strip above the lanes: only on the Edit page (the panel also sits on Deliver and Color)
    addViewOption("show_timeline_overview", T("Überblick-Timeline"), "timeline/overview", false,
                  [this](bool on) { m_timeline->setOverviewEnabled(on); });
    m_timeline->setOverviewOnPage(m_page == Page::Edit);
    connect(m_pages, &QStackedWidget::currentChanged, m_timeline,
            [this] { m_timeline->setOverviewOnPage(m_page == Page::Edit); });
    // Track height in three steps (the wheel changes it freely from there; the start height: Settings › Timeline)
    QMenu* heightMenu = viewOpts->addMenu(T("Spurhöhe"));
    for (const auto& [id, text, step] : {std::tuple{"track_height_small", T("Klein"), TimelineOptions::TrackHeight::Small},
                                         std::tuple{"track_height_medium", T("Mittel"), TimelineOptions::TrackHeight::Medium},
                                         std::tuple{"track_height_large", T("Groß"), TimelineOptions::TrackHeight::Large}})
        makeAction(heightMenu, id, text, QKeySequence(), [this, step] { setTrackHeightStep(step); });
    viewOpts->addSeparator();
    // On the Studio page the keys zoom its tracks (their own view), elsewhere the timeline
    const auto zoom = [this, tv](double factor) {
        if (m_page == Page::Studio && m_studioPage) m_studioPage->tracks()->zoomBy(factor);
        else tv->zoomBy(factor);
    };
    makeAction(viewOpts, "zoom_in", T("Hineinzoomen"), QKeySequence("Ctrl+="), [zoom] { zoom(1.5); });
    makeAction(viewOpts, "zoom_out", T("Herauszoomen"), QKeySequence("Ctrl+-"), [zoom] { zoom(1 / 1.5); });
    // On the Studio page the key fits its tracks (its own view, the page's "Fit" button), elsewhere the timeline
    makeAction(viewOpts, "zoom_fit", T("Ganze Timeline zeigen"), QKeySequence("Shift+Z"), [this, tv] {
        if (m_page == Page::Studio && m_studioPage) m_studioPage->tracks()->fit();
        else tv->zoomToFit();
    });
    // No default key: editors share none for it (Kdenlive's Shift+L sits in the J/K/L transport family)
    timeline->addSeparator();
    makeAction(timeline, "lock_tracks", T("Spuren sperren/entsperren (Auswahl, sonst Zielspuren)"), QKeySequence(),
               [this] { m_editor->toggleSelectionTracksLock(); });
    // Text to speech (engine/Tts): a spoken voice clip at the playhead
    makeAction(timeline, "speech", T("Sprechertext…"), QKeySequence(), [this] { speechDialog(); });

    QMenu* play = menuBar()->addMenu(T("&Wiedergabe"));
    // Space while it plays: stop there or, by choice (Settings › Timeline), go back to where it started
    makeAction(play, "play_pause", T("Abspielen/Pause"), QKeySequence(Qt::Key_Space), [this] {
        if (m_engine->speed() != 0.0 && TimelineOptions::spaceReturns()) stopAndReturn();
        else m_engine->togglePlay();
    });
    // J/K/L (JklKeys): J/L faster with every press, K stops; K held + J/L tapped = one frame, held = half speed
    QAction* jklBack = makeAction(play, "shuttle_back", T("Rückwärts (J)"), QKeySequence("J"), [this] {
        if (m_jkl) m_jkl->shuttlePressed(-1);
    });
    QAction* jklStop = makeAction(play, "stop", T("Stopp (K)"), QKeySequence("K"), [this] {
        if (m_jkl) m_jkl->stopPressed();
    });
    makeAction(play, "stop_return", T("Stopp und zurück zur Startposition"), QKeySequence(), [this] { stopAndReturn(); });
    QAction* jklForward = makeAction(play, "shuttle_fwd", T("Vorwärts (L)"), QKeySequence("L"), [this] {
        if (m_jkl) m_jkl->shuttlePressed(1);
    });
    delete m_jkl; // (actions built again: a new set)
    m_jkl = new JklKeys(jklBack, jklStop, jklForward,
                        {[this] { return m_engine->speed(); }, [this](double speed) { m_engine->setSpeed(speed); },
                         [this](int frames) { stepFrames(frames); }, [this] { m_engine->pause(); }},
                        this);
    play->addSeparator();
    makeAction(play, "frame_prev", T("1 Frame zurück"), QKeySequence(Qt::Key_Left), [this] { stepFrames(-1); });
    makeAction(play, "frame_next", T("1 Frame vor"), QKeySequence(Qt::Key_Right), [this] { stepFrames(1); });
    // The big step: 1 second or the user's size (Settings › Timeline; the texts follow it, updateStepTexts)
    makeAction(play, "second_prev", TimelineOptions::stepActionText(TimelineOptions::StepAction::Back, TimelineOptions::bigStep()),
               QKeySequence("Shift+Left"),
               [this] { stepFrames(-TimelineOptions::stepFrames(TimelineOptions::bigStep(), m_project->fps())); });
    makeAction(play, "second_next",
               TimelineOptions::stepActionText(TimelineOptions::StepAction::Forward, TimelineOptions::bigStep()),
               QKeySequence("Shift+Right"),
               [this] { stepFrames(TimelineOptions::stepFrames(TimelineOptions::bigStep(), m_project->fps())); });
    makeAction(play, "edit_prev", T("Vorheriger Schnittpunkt"), QKeySequence(Qt::Key_Up), [this] { jumpToEdit(-1); });
    makeAction(play, "edit_next", T("Nächster Schnittpunkt"), QKeySequence(Qt::Key_Down), [this] { jumpToEdit(1); });
    // Jumps: playback after them as the user chose (PlayheadMove; Standard = stop). Frame/second steps always pause
    makeAction(play, "go_start", T("Zum Anfang"), QKeySequence(Qt::Key_Home), [this] {
        PlayheadMove::jump(m_engine, PlayheadMove::Source::Key, [this] { m_engine->seek(0); });
    });
    makeAction(play, "go_end", T("Zum Ende"), QKeySequence(Qt::Key_End), [this] {
        PlayheadMove::jump(m_engine, PlayheadMove::Source::Key,
                           [this] { m_engine->seek(TimelineOps::endFrame(m_project->timeline())); });
    });
    // Loop playback in the In/Out range (export unaffected): only while a range exists, removing it switches the loop
    // off (nothing loops by accident) - unless the user chose the whole timeline for no range (Settings › Timeline).
    // Off at every start, unless the user chose to remember it: then the last switch by hand comes back once the
    // loop is possible. No default key.
    auto* loop = makeAction(play, "loop_inout", T("Im Bereich wiederholen"), QKeySequence(), [] {});
    loop->setCheckable(true);
    loop->setChecked(m_engine->looping()); // (built again, rebuildUi: the loop stays as it was)
    auto restore = std::make_shared<bool>(!m_loopRestored && TimelineOptions::loopAtStart()); // only at the start
    m_loopRestored = true;
    m_applyLoop = [this, tv, loop, restore] {
        const Timeline& tl = m_project->timeline();
        const bool range = tl.markIn >= 0 || tl.markOut >= 0;
        const bool possible = range || TimelineOptions::loopWholeTimeline();
        if (possible && *restore) {
            *restore = false;
            if (!loop->isChecked()) loop->setChecked(true); // comes back here through toggled
        }
        if (!possible && loop->isChecked()) loop->setChecked(false);
        loop->setEnabled(possible);
        loop->setText(range || !possible ? T("Im Bereich wiederholen") : T("Ganze Timeline wiederholen"));
        const bool on = loop->isChecked() && possible;
        tv->setLoopInOut(on && range);
        tv->setLoopWhole(on && !range);
        if (on && range) m_engine->setLoopRange(std::max(0, tl.markIn), tl.markOut >= 0 ? tl.markOut : INT_MAX);
        else if (on) m_engine->setLoopRange(0, INT_MAX); // the whole timeline: wraps at its end
        else m_engine->setLoopRange(-1, -1);
    };
    connect(loop, &QAction::toggled, this, [this] { m_applyLoop(); });
    // A switch by hand (menu, key, the ruler's menu) is the wish a remembered loop keeps (test runs: not stored)
    const auto wish = [this](bool on) {
        if (!m_autosaveDisabled) TimelineOptions::setLoopWish(on);
    };
    connect(loop, &QAction::triggered, this, wish);
    connect(tv, &TimelineView::loopInOutRequested, loop, [loop, wish](bool on) {
        loop->setChecked(on);
        wish(on);
    });
    connect(m_project, &Project::timelineChanged, m_ui, [this] { m_applyLoop(); });
    m_applyLoop();
    // Sound while scrubbing (Settings › Timeline): Shift+S like DaVinci and Final Cut
    m_scrubAudioAction = makeAction(play, "scrub_audio", T("Ton beim Scrubben"), QKeySequence("Shift+S"), [] {});
    m_scrubAudioAction->setCheckable(true);
    m_scrubAudioAction->setChecked(m_engine->scrubAudio());
    connect(m_scrubAudioAction, &QAction::toggled, this, [this](bool on) {
        m_engine->setScrubAudio(on);
        if (!m_autosaveDisabled) TimelineOptions::setScrubAudio(on);
    });
    makeAction(play, "show_timeline", T("Timeline in der Vorschau zeigen"), QKeySequence("Q"),
              [this, tv] { m_engine->showTimeline(tv->playhead()); });
    buildMulticamViewerAction(play);
    // Like DaVinci "Grab Still" (Ctrl+Alt+G), here saved directly as PNG
    auto* grab = makeAction(play, "grab_still", T("Standbild exportieren…"), QKeySequence("Ctrl+Alt+G"), [this] { grabStill(); });
    m_viewer->addAction(grab);
    m_viewer->setContextMenuPolicy(Qt::ActionsContextMenu);
    play->addSeparator();
    // Like DaVinci (Playback → Use Proxy Media if Available); export always uses the originals
    auto* useProxy = makeAction(play, "use_proxy", T("Proxy-Medien verwenden, falls vorhanden"), QKeySequence(), [] {});
    useProxy->setCheckable(true);
    useProxy->setChecked(m_engine->proxies()->enabled());
    connect(useProxy, &QAction::toggled, m_engine->proxies(), &ProxyManager::setEnabled);
    // Generate proxies without the Media Pool: the selected clips, the whole timeline, the whole pool. The count of
    // missing files (or why there is nothing to do) in each entry's text, updated when the menu opens
    QMenu* proxyMenu = play->addMenu(T("Proxy-Medien erzeugen"));
    proxyMenu->setObjectName("proxy_generate_menu");
    struct ProxyEntry {
        const char* id;
        const char* text;
        ProxyChoice::Scope scope;
    };
    static constexpr ProxyEntry kProxyEntries[] = {
        {"proxy_generate_selected", N_("für ausgewählte Clips"), ProxyChoice::Scope::Selected},
        {"proxy_generate_timeline", N_("für alle Clips der Timeline"), ProxyChoice::Scope::Timeline},
        {"proxy_generate_pool", N_("für alle Medien im Pool"), ProxyChoice::Scope::Pool},
    };
    for (const ProxyEntry& e : kProxyEntries)
        makeAction(proxyMenu, e.id, T(e.text), QKeySequence(), [this, scope = e.scope] { generateProxies(int(scope)); });
    connect(proxyMenu, &QMenu::aboutToShow, this, [this, proxyMenu] {
        const QList<QAction*> actions = proxyMenu->actions();
        for (int i = 0; i < actions.size() && i < int(std::size(kProxyEntries)); ++i) {
            const QStringList files = proxyFiles(int(kProxyEntries[i].scope));
            const int missing = int(m_engine->proxies()->missing(files).size());
            int pending = 0;
            for (const QString& f : files) pending += m_engine->proxies()->isPending(f) ? 1 : 0;
            actions[i]->setText(ProxyChoice::label(T(kProxyEntries[i].text), int(files.size()), missing, pending));
            actions[i]->setEnabled(missing > 0);
        }
    });
    // Proxy files no open or recent project needs: list, size, delete after asking (also in the Media Pool's menu)
    auto* cleanProxies = makeAction(play, "proxy_cleanup", T("Proxy-Medien aufräumen…"), QKeySequence(), [this] {
        // The open project as it is when deleting (it may change while the dialog is open) and its autosave
        const QStringList autosave = m_autosaveSlot && !m_autosaveDisabled ? QStringList{autosavePath()} : QStringList{};
        if (const qint64 freed = ProxyCleanupDialog::run(this, [this] { return m_project->data(); }, m_engine->proxies(), autosave);
            freed > 0)
            statusBar()->showMessage(T("Proxy-Medien aufgeräumt: %1 frei").arg(ProxyCleanup::sizeText(freed)), 8000);
    });
    connect(m_mediaPool, &MediaPool::proxyCleanupRequested, cleanProxies, &QAction::trigger);
    connect(m_mediaPool, &MediaPool::partsRequested, this, [this](const QStringList& paths, PlaceParts parts) {
        offerClipFormat(paths, true); // first clip in an empty timeline: adapt project format?
        const int track = parts == PlaceParts::Sound ? m_editor->targetAudioTrack() : m_editor->targetVideoTrack();
        m_editor->addMediaAt(paths, m_timeline->view()->playhead(), track, parts);
    });
    connect(m_mediaPool, &MediaPool::scenesRequested, this, [this](const QString& path) { detectScenes(path, 0); });
    connect(m_mediaPool, &MediaPool::slideshowRequested, this, &MainWindow::insertSlideshow);
    connect(m_mediaPool, &MediaPool::editRequested, this, [this](const QString& path, int how) {
        using SE = Editor::SourceEditMode;
        sourceEditPath(how == 0 ? SE::Insert : how == 1 ? SE::PlaceOnTop : SE::AppendAtEnd, path);
    });
    // Before/After like DaVinci (Shift+D, Bypass Color Grades): preview only, export always with correction
    auto* bypass = makeAction(play, "color_bypass", T("Farbkorrektur umgehen (Vorher/Nachher)"), QKeySequence("Shift+D"),
                              [] {});
    bypass->setCheckable(true);
    bypass->setChecked(m_engine->colorBypass()); // (built again, rebuildUi: as it is)
    connect(bypass, &QAction::toggled, m_engine, &Engine::setColorBypass);
    connect(m_engine, &Engine::colorBypassChanged, bypass, &QAction::setChecked);
    // Like DaVinci (Preferences → Decode Options → use GPU for H.264/H.265): preview and export
    auto* gpuDecode = makeAction(play, "gpu_decode", T("Grafikkarte zum Dekodieren nutzen"), QKeySequence(), [] {});
    gpuDecode->setCheckable(true);
    gpuDecode->setChecked(Video::Hardware::enabled());
    connect(gpuDecode, &QAction::toggled, this, [this](bool on) {
        Video::Hardware::setEnabled(on);
        statusBar()->showMessage(T("Gilt für Clips, die ab jetzt geöffnet werden (alle nach einem Neustart)"), 6000);
    });
    // Everything on the CPU (no hardware decoding, no GPU viewer) for machines whose graphics driver misbehaves
    auto* compat = makeAction(play, "compat_cpu", T("Kompatibilitätsmodus: CPU-Weg (ohne Grafikkarte)"), QKeySequence(),
                              [] {});
    compat->setCheckable(true);
    compat->setChecked(CpuPath::on());
    connect(compat, &QAction::toggled, this, [this](bool on) {
        CpuPath::setOn(on);
        offerRestart(T("Der Kompatibilitätsmodus wirkt nach dem Neustart von schneidi."), T("Jetzt neu starten"),
                     T("Später"));
    });
    // Like DaVinci (Playback → Render Cache: None/Smart/User); export always renders from the originals
    QMenu* cacheMenu = play->addMenu(T("Render-Cache"));
    auto* cacheGroup = new QActionGroup(cacheMenu);
    for (const auto& [id, text, mode] : {std::tuple{"render_cache_off", N_("Aus"), RenderCache::Mode::Off},
                                         std::tuple{"render_cache_smart", N_("Smart"), RenderCache::Mode::Smart},
                                         std::tuple{"render_cache_user", N_("Benutzer"), RenderCache::Mode::User}}) {
        const RenderCache::Mode m = mode;
        QAction* a = makeAction(play, id, T("Render-Cache: %1").arg(T(text)), QKeySequence(),
                                [this, m] { m_engine->renderCache()->setMode(m); });
        play->removeAction(a); // settings category "Wiedergabe", shown in the submenu
        a->setText(T(text));
        a->setCheckable(true);
        a->setChecked(m_engine->renderCache()->mode() == m);
        cacheGroup->addAction(a);
        cacheMenu->addAction(a);
    }
    cacheMenu->addSeparator();
    QAction* clearCache = makeAction(play, "render_cache_clear", T("Render-Cache löschen"), QKeySequence(),
                                     [this] { m_engine->renderCache()->clear(); });
    play->removeAction(clearCache);
    cacheMenu->addAction(clearCache);
    // Size limit: beyond it the least recently used files go (files of the open timeline stay)
    QMenu* limitMenu = cacheMenu->addMenu(T("Größenlimit"));
    auto* limitGroup = new QActionGroup(limitMenu);
    for (const int gb : {10, 20, 50, 100, 0}) {
        QAction* a = limitMenu->addAction(gb ? T("%1 GB").arg(gb) : T("Unbegrenzt"));
        a->setCheckable(true);
        a->setData(qint64(gb) * 1024 * 1024 * 1024);
        limitGroup->addAction(a);
        connect(a, &QAction::triggered, this, [this, a] { m_engine->renderCache()->setLimit(a->data().toLongLong()); });
    }
    QAction* usedInfo = cacheMenu->addAction(QString());
    usedInfo->setEnabled(false);
    connect(cacheMenu, &QMenu::aboutToShow, this, [this, limitGroup, usedInfo] {
        const RenderCache* rc = m_engine->renderCache();
        for (QAction* a : limitGroup->actions()) a->setChecked(a->data().toLongLong() == rc->limit());
        usedInfo->setText(T("Belegt: %1").arg(QLocale().formattedDataSize(rc->usedBytes(), 1, QLocale::DataSizeTraditionalFormat)));
    });

    // Audio output: buffer size (against crackling, takes effect from the next play) and on Windows the driver
    QMenu* audioMenu = play->addMenu(T("Audio-Ausgabe"));
    auto* bufferGroup = new QActionGroup(audioMenu);
    for (const auto& [samples, text] : {std::pair{1024, N_("Puffer klein (1024, wenig Verzögerung)")},
                                        std::pair{2048, N_("Puffer mittel (2048)")},
                                        std::pair{4096, N_("Puffer groß (4096, gegen Knacken)")}}) {
        QAction* a = audioMenu->addAction(T(text));
        a->setCheckable(true);
        a->setChecked(Engine::audioBuffer() == samples);
        bufferGroup->addAction(a);
        a->setData(samples);
        connect(a, &QAction::triggered, this, [this, n = samples] { m_engine->setAudioBuffer(n); });
    }
    // The player grows the buffer by itself after a dropout: the menu shows what is set when it opens
    connect(audioMenu, &QMenu::aboutToShow, this, [bufferGroup] {
        for (QAction* a : bufferGroup->actions()) a->setChecked(a->data().toInt() == Engine::audioBuffer());
    });
    // Output device like DaVinci (Video and Audio I/O → Speaker Setup); only the own sound engine can choose one. The
    // list is read when the menu opens: devices come and go.
    {
        QMenu* outputMenu = audioMenu->addMenu(T("Ausgabegerät"));
        connect(outputMenu, &QMenu::aboutToShow, this, [this, outputMenu] {
            outputMenu->clear();
            auto* group = new QActionGroup(outputMenu);
            const QString current = Engine::audioOutput();
            auto add = [&](const QString& id, const QString& text) {
                QAction* a = outputMenu->addAction(text);
                a->setCheckable(true);
                a->setChecked(id == current);
                group->addAction(a);
                connect(a, &QAction::triggered, this, [this, id] { m_engine->setAudioOutput(id); });
            };
            add(QString(), T("Systemstandard"));
            outputMenu->addSeparator();
            bool found = current.isEmpty();
            for (const Audio::Device::Output& o : Audio::Device::outputs(Engine::audioDriver())) {
                add(o.id, o.name);
                found = found || o.id == current;
            }
            if (!found) add(current, T("%1 (nicht angeschlossen)").arg(current));
        });
    }
#ifdef Q_OS_WIN
    audioMenu->addSeparator();
    auto* driverGroup = new QActionGroup(audioMenu);
    for (const auto& [id, text] : {std::pair{"directsound", N_("Treiber: DirectSound (Standard)")},
                                   std::pair{"wasapi", N_("Treiber: WASAPI")}}) {
        QAction* a = audioMenu->addAction(T(text));
        a->setCheckable(true);
        a->setChecked(Engine::audioDriver() == id);
        driverGroup->addAction(a);
        connect(a, &QAction::triggered, this, [this, driver = QString(id)] {
            if (driver == Engine::audioDriver()) return;
            Engine::setAudioDriver(driver);
            offerRestart(T("Der Audiotreiber ändert sich nach dem Neustart von schneidi."), T("Jetzt neu starten"),
                         T("Später"));
        });
    }
#endif

    buildVoiceoverActions(play, audioMenu);

    // Color menu like DaVinci (Color → Apply Grade from One/Two Clips Prior); works on the Color page
    QMenu* colorMenu = menuBar()->addMenu(T("&Farbe"));
    makeAction(colorMenu, "grade_copy", T("Farbkorrektur kopieren (Seite Farbe: Strg+C)"), QKeySequence(),
               [this] { colorPanel()->copyGrade(); });
    makeAction(colorMenu, "grade_paste", T("Farbkorrektur einfügen (Seite Farbe: Strg+V)"), QKeySequence(),
               [this] { colorPanel()->pasteGrade(); });
    makeAction(colorMenu, "grade_prev", T("Farbkorrektur vom vorigen Clip übernehmen"), QKeySequence("="), [this] {
        if (m_page == Page::Color) colorPanel()->gradeFromPrevious(1);
    });
    makeAction(colorMenu, "grade_prev2", T("Farbkorrektur vom vorvorigen Clip übernehmen"), QKeySequence("-"), [this] {
        if (m_page == Page::Color) colorPanel()->gradeFromPrevious(2);
    });
    colorMenu->addSeparator();
    // Windows of the Color page: choose the next layer (whole picture → window 1 → …), add one at the playhead clip
    makeAction(colorMenu, "color_next_layer", T("Nächstes Fenster wählen"), QKeySequence(), [this] {
        showPage(Page::Color);
        colorPanel()->nextLayer();
    });
    makeAction(colorMenu, "color_add_window", T("Fenster hinzufügen"), QKeySequence(), [this] {
        showPage(Page::Color);
        colorPanel()->addWindow("ellipse");
    });

    QMenu* workspace = menuBar()->addMenu(T("&Arbeitsbereich"));
    makeAction(workspace, "page_media", T("Seite Medien"), QKeySequence("Shift+2"), [this] { showPage(Page::Media); });
    makeAction(workspace, "page_direct", T("Seite Regie"), QKeySequence("Shift+1"), [this] { showPage(Page::Direct); });
    makeAction(workspace, "page_edit", T("Seite Schneiden"), QKeySequence("Shift+4"), [this] { showPage(Page::Edit); });
    makeAction(workspace, "page_comp", T("Seite Compositing"), QKeySequence("Shift+3"), [this] { showPage(Page::Comp); });
    makeAction(workspace, "page_color", T("Seite Farbe"), QKeySequence("Shift+5"), [this] { showPage(Page::Color); });
    makeAction(workspace, "page_studio", T("Seite Studio"), QKeySequence("Shift+7"), [this] { showPage(Page::Studio); });
    makeAction(workspace, "page_deliver", T("Seite Export"), QKeySequence("Shift+8"), [this] { showPage(Page::Deliver); });
    // The panel under the mouse (else the one with the focus) goes back/forward: bins, folders, compound clips.
    // Default on the mouse side buttons (InputBindings::defaultMouse)
    makeAction(workspace, "nav_back", T("Zurück (Bin, Ordner, Verschachtelung)"), QKeySequence(), [this] { navigate(false); });
    makeAction(workspace, "nav_forward", T("Vor (Bin, Ordner)"), QKeySequence(), [this] { navigate(true); });
    // The same checkboxes as the right-click on the page bar
    QMenu* visiblePages = workspace->addMenu(T("Sichtbare Seiten"));
    visiblePages->setObjectName("visiblePagesMenu");
    connect(visiblePages, &QMenu::aboutToShow, this, [this, visiblePages] { fillPagesMenu(visiblePages); });
    fillPagesMenu(visiblePages); // filled from the start: menu searches and tests find the entries
    makeAction(workspace, "toggle_effects", T("Effektbibliothek ein/aus"), QKeySequence(),
               [this] { if (m_effectsToggle->isEnabled()) m_effectsToggle->toggle(); });
    makeAction(workspace, "toggle_media_storage", T("Dateibrowser ein/aus"), QKeySequence(),
               [this] { if (m_storageToggle->isEnabled()) m_storageToggle->toggle(); });
    makeAction(workspace, "toggle_mixer", T("Mischpult ein/aus"), QKeySequence(),
               [this] { if (m_mixerToggle->isEnabled()) m_mixerToggle->toggle(); });
    makeAction(workspace, "toggle_transcript", T("Transkript ein/aus"), QKeySequence(),
               [this] { if (m_transcriptToggle->isEnabled()) m_transcriptToggle->toggle(); });
    // DaVinci: Workspace > Video Scopes (Ctrl+Shift+W); here the scope panel of the Color page
    makeAction(workspace, "toggle_scopes", T("Messanzeigen ein/aus"), QKeySequence("Ctrl+Shift+W"), [this] {
        ensureColorPage();
        if (m_scopesWindow) {
            setScopesDetached(false);
            m_scopes->hide();
            m_scopesSlot->hide();
            QSettings().setValue("color/scopesVisible", false);
            return;
        }
        const bool show = !m_scopesSlot->isVisibleTo(m_colorBottom);
        m_scopes->setVisible(show);
        m_scopesSlot->setVisible(show);
        QSettings().setValue("color/scopesVisible", show);
        if (show) showPage(Page::Color);
    });
    m_scopesWindowAction = makeAction(workspace, "scopes_window", T("Messanzeigen im eigenen Fenster"), QKeySequence(),
                                      [this] { setScopesDetached(m_scopesWindowAction->isChecked()); });
    m_scopesWindowAction->setCheckable(true);
    m_scopesWindowAction->setChecked(m_scopesWindow != nullptr);
    workspace->addSeparator();
    // Large viewer (DaVinci: Enhanced Viewer, Premiere: Maximize Frame): the side panels hide, the viewer takes their
    // room. No default key: DaVinci's Alt+F opens the File menu where it is "&File" (English, French)
    m_largeAction = makeAction(workspace, "viewer_large", T("Große Vorschau"), QKeySequence(),
                               [this] { setViewerLarge(m_largeAction->isChecked()); });
    m_largeAction->setCheckable(true);
    m_viewer->addViewAction(m_largeAction, Viewer::ViewIcon::Large);
    m_largeEscape = new QShortcut(QKeySequence(Qt::Key_Escape), this, [this] { setViewerLarge(false); });
    m_largeEscape->setEnabled(false);
    // Full-screen viewer (DaVinci: Cinema Viewer, Ctrl+F there too): only the picture on the whole screen
    m_fullScreenAction = makeAction(workspace, "viewer_full_screen", T("Vorschau im Vollbild"), QKeySequence("Ctrl+F"),
                                    [this] { setViewerFullScreen(m_fullScreenAction->isChecked()); });
    m_fullScreenAction->setCheckable(true);
    m_viewer->addViewAction(m_fullScreenAction, Viewer::ViewIcon::FullScreen);
    // The whole program full screen (browsers: F11 - here Replace like in other editors, so Ctrl+F11; rebindable)
    m_appFullScreenAction = makeAction(workspace, "app_full_screen", T("Programm im Vollbild"), QKeySequence("Ctrl+F11"),
                                       [this] { setAppFullScreen(m_appFullScreenAction->isChecked()); });
    m_appFullScreenAction->setCheckable(true);
    // Preview on a second monitor (ui/SecondScreen): the key moves it on to the next monitor, after the last one back
    m_secondScreenAction = makeAction(workspace, "viewer_second_screen", T("Vorschau auf zweitem Monitor"),
                                      QKeySequence("Ctrl+Shift+F"), [this] {
                                          moveViewerToNextScreen();
                                          m_secondScreenAction->setChecked(m_output != nullptr);
                                      });
    m_secondScreenAction->setCheckable(true);
    // What the main window does meanwhile (the same choice as Settings › General), right beside the toggle and on the
    // viewer's right-click while the preview is on the monitor
    QMenu* screenMode = workspace->addMenu(T("Hauptfenster bei zweitem Monitor"));
    screenMode->setObjectName("second_screen_mode_menu");
    auto* screenModeGroup = new QActionGroup(screenMode);
    for (const auto& [mode, id, text] :
         {std::tuple{SecondScreenPlan::Mode::KeepArea, "second_screen_keep_area", N_("Quellclips zeigen")},
          std::tuple{SecondScreenPlan::Mode::HideViewer, "second_screen_hide_viewer", N_("Vorschau-Fläche ausblenden")}}) {
        QAction* a = makeAction(screenMode, id, T(text), QKeySequence(), [this, m = mode] { setSecondScreenMode(m); });
        a->setCheckable(true);
        a->setChecked(m_secondScreenMode == mode);
        screenModeGroup->addAction(a);
        m_secondScreenModeActions[int(mode)] = a;
    }
    m_viewerScreenModeMenu = new QMenu(T("Hauptfenster bei zweitem Monitor"), m_viewer);
    m_viewerScreenModeMenu->setObjectName("viewer_second_screen_mode_menu");
    m_viewerScreenModeMenu->addActions(screenModeGroup->actions());
    m_viewerScreenModeMenu->menuAction()->setVisible(false); // only while the preview is on the monitor
    m_viewer->addAction(m_viewerScreenModeMenu->menuAction());
    connect(m_engine, &Engine::frameReady, m_ui, [this](const QImage& frame) { feedPreviewOutput(frame); });
    // The viewer's page while the program is on the monitor: its button brings the preview back
    connect(m_viewer, &Viewer::programBackWanted, this, [this] { showPreviewOn(nullptr); });
    connect(m_viewer, &Viewer::areaHideWanted, this, [this] { setSecondScreenMode(SecondScreenPlan::Mode::HideViewer); });
    connect(qGuiApp, &QGuiApplication::screenAdded, m_ui, [this] { screensChanged(nullptr); });
    connect(qGuiApp, &QGuiApplication::screenRemoved, m_ui, [this](QScreen* removed) { screensChanged(removed); });
    // Panel sets of the Edit page and panel sizes (remembered per page, MainWindow::applySizes)
    QMenu* panels = workspace->addMenu(T("Bereiche"));
    makeAction(panels, "panels_standard", T("Standard (Medienpool, Inspektor)"), QKeySequence(),
               [this] { applyPanelSet(true, false, false, false, false, true); });
    makeAction(panels, "panels_simple", T("Einfach (nur Medienpool)"), QKeySequence(),
               [this] { applyPanelSet(true, false, false, false, false, false); });
    makeAction(panels, "panels_transcript", T("Schnitt nach Text (mit Transkript)"), QKeySequence(),
               [this] { applyPanelSet(true, false, false, true, false, true); });
    makeAction(panels, "panels_audio", T("Ton (mit Mischpult)"), QKeySequence(),
               [this] { applyPanelSet(true, true, false, false, true, true); });
    makeAction(panels, "panels_all", T("Alle Bereiche"), QKeySequence(),
               [this] { applyPanelSet(true, true, true, true, true, true); });
    panels->addSeparator();
    // The AI chat beside all pages, docked left or right
    makeAction(panels, "toggle_ai_chat", T("KI-Chat ein/aus"), QKeySequence(), [this] { m_chatToggle->toggle(); });
    makeAction(panels, "ai_chat_left", T("KI-Chat links andocken"), QKeySequence(), [this] {
        showAiChat(true);
        emit m_chatPanel->sideRequested(true);
    });
    makeAction(panels, "ai_chat_right", T("KI-Chat rechts andocken"), QKeySequence(), [this] {
        showAiChat(true);
        emit m_chatPanel->sideRequested(false);
    });
    makeAction(panels, "ai_chat_voice", T("KI-Chat: Spracheingabe"), QKeySequence(), [this] { toggleChatVoice(); });
    panels->addSeparator();
    makeAction(panels, "layout_reset", T("Bereichsgrößen zurücksetzen"), QKeySequence(), [this] { resetSizes(); });
    // What AIs connected to the app did (also opens with a click on the AI indicator)
    makeAction(workspace, "ai_log", T("KI-Protokoll…"), QKeySequence(), [this] { showAiLog(); });
    makeAction(workspace, "extensions", T("Erweiterungen…"), QKeySequence(), [this] {
        ExtensionsDialog dlg(this);
        dlg.exec();
    });
    workspace->addSeparator();
    // Language: applied at once (the window builds its widgets again in it: rebuildUi)
    QMenu* langMenu = workspace->addMenu(T("Sprache"));
    auto* langGroup = new QActionGroup(langMenu);
    for (const I18n::Language& l : I18n::languages()) {
        QAction* a = langMenu->addAction(l.name);
        a->setCheckable(true);
        a->setChecked(I18n::language() == l.code);
        langGroup->addAction(a);
        connect(a, &QAction::triggered, this, [this, lang = l.code] {
            if (I18n::language() == lang) return;
            I18n::setLanguage(lang);
            applyLookChange();
        });
    }
    // Design (UI colors): applied at once, like the language
    makeAction(workspace, "design", T("Design…"), QKeySequence(), [this] {
        if (DesignDialog(this).exec() == QDialog::Accepted) applyLookChange();
    });
    // What every AI should know about this user (also in the AI panel's menu)
    makeAction(workspace, "ai_memory", T("Regeln und Notizen für die KI…"), QKeySequence(), [this] { editAiMemory(); });
    // Brand kit (0.18): the global kit or the project's own; titles that reference it follow (one undo step). Logo and
    // intro/outro go into the timeline only when asked for here.
    QMenu* brandMenu = workspace->addMenu(T("Branding"));
    makeAction(brandMenu, "brand_kit", T("Branding…"), QKeySequence(), [this] { editBrandKit(); });
    brandMenu->addSeparator();
    // A kit file into the Media Pool (the Editor ops place only what is there); false = no such file
    auto brandMedia = [this](const QString& path, const QString& none) {
        if (path.isEmpty() || !QFileInfo::exists(path)) {
            QMessageBox::information(this, T("Branding"),
                                     path.isEmpty() ? none : T("Datei nicht gefunden: %1").arg(path));
            return false;
        }
        if (!m_project->mediaInfo(path)) m_mediaPool->importFiles({path});
        return m_project->mediaInfo(path) != nullptr;
    };
    makeAction(brandMenu, "brand_logo", T("Logo einfügen"), QKeySequence(), [this, brandMedia] {
        if (!brandMedia(m_project->effectiveBrand().logo, T("Das Branding hat kein Logo."))) return;
        if (!m_editor->addBrandLogo())
            QMessageBox::information(this, T("Branding"), T("Die Timeline ist leer: das Logo kommt über ihre ganze Länge."));
    });
    makeAction(brandMenu, "brand_intro_outro", T("Intro/Outro einfügen"), QKeySequence(), [this, brandMedia] {
        const BrandKit kit = m_project->effectiveBrand();
        if (kit.intro.isEmpty() && kit.outro.isEmpty()) {
            brandMedia({}, T("Das Branding hat kein Intro und kein Outro."));
            return;
        }
        if (!kit.intro.isEmpty() && !brandMedia(kit.intro, {})) return;
        if (!kit.outro.isEmpty() && !brandMedia(kit.outro, {})) return;
        m_editor->addIntroOutro();
    });
    // Viewer zoom (pure display; the timeline view is not touched): fit, 50/100/200 %, menu also on the viewer's bar.
    // Alt+digits target tracks/multicam angles, so only fit has a default key (Ctrl+wheel over the picture zooms)
    // At 100 % and more the preview comes at the project size instead of scaled down
    QMenu* zoomMenu = workspace->addMenu(T("Vorschau-Zoom"));
    auto* zoomGroup = new QActionGroup(zoomMenu);
    QList<QAction*> zoomActions;
    for (const auto& [id, text, key, factor] :
         {std::tuple{"viewer_zoom_fit", N_("Einpassen"), "Alt+0", FrameView::kFit},
          std::tuple{"viewer_zoom_50", N_("50 %"), "", 0.5}, std::tuple{"viewer_zoom_100", N_("100 %"), "", 1.0},
          std::tuple{"viewer_zoom_200", N_("200 %"), "", 2.0}}) {
        QAction* a = makeAction(zoomMenu, id, T(text), QKeySequence(key), [this, f = factor] { m_viewer->setZoom(f); });
        a->setCheckable(true);
        a->setChecked(factor == FrameView::kFit);
        a->setData(factor);
        zoomGroup->addAction(a);
        zoomActions << a;
    }
    m_viewer->addZoomActions(zoomActions);
    connect(m_viewer, &Viewer::zoomChanged, zoomGroup, [zoomActions](double z) {
        for (QAction* a : zoomActions) a->setChecked(a->data().toDouble() == z); // Ctrl+wheel: maybe no step checked
    });
    connect(m_viewer, &Viewer::fullSizeWanted, m_engine, &Engine::setPreviewFullSize);
    // Preview resolution, main window and second monitor separately (engine/PreviewResolution); also on the viewer's
    // right-click
    QMenu* resMenu = workspace->addMenu(T("Vorschau-Auflösung"));
    resMenu->setObjectName("preview_resolution_menu");
    for (const auto& [target, title, prefix] :
         {std::tuple{PreviewResolution::Target::Viewer, N_("Hauptfenster"), "preview_res_viewer"},
          std::tuple{PreviewResolution::Target::Monitor, N_("Zweiter Monitor"), "preview_res_monitor"}}) {
        QMenu* sub = resMenu->addMenu(T(title));
        auto* group = new QActionGroup(sub);
        sub->setToolTipsVisible(true); // the size each entry gives (updateResolutionMenus)
        for (const PreviewResolution::Choice choice : PreviewResolution::kChoices) {
            const QString suffix = "_" + PreviewResolution::toStored(choice);
            QAction* a = makeAction(sub, QString(prefix) + suffix, PreviewResolution::label(choice), QKeySequence(),
                                    [this, t = target, c = choice] { setPreviewResolution(t, c); });
            a->setCheckable(true);
            a->setChecked(previewResolution(target) == choice);
            group->addAction(a);
            m_resolutionActions[int(target)][int(choice)] = a;
        }
    }
    m_viewer->addAction(resMenu->menuAction());
    connect(m_viewer, &Viewer::previewEdgeWanted, this, &MainWindow::updatePreviewEdge); // automatic follows its size
    updatePreviewEdge();

    // Help: log file for error messages (Windows has no terminal)
    QMenu* help = menuBar()->addMenu(T("&Hilfe"));
    // Command search (app/CommandPalette.h): every command, switch and setting by name, in the UI language or English.
    // Ctrl+K (other sets: their program's usual key, InputBindings presets)
    makeAction(help, "command_palette", T("Befehl suchen…"), QKeySequence("Ctrl+K"), [this] { commandSearch(); });
    installPaletteKeys();
    help->addSeparator();
    makeAction(help, "open_log_folder", T("Log-Ordner öffnen"), QKeySequence(),
               [] { QDesktopServices::openUrl(QUrl::fromLocalFile(Log::directory())); });
    makeAction(help, "check_updates", T("Nach Updates suchen…"), QKeySequence(), [this] { checkForUpdates(true); });
    // Report a bug: a prefilled GitHub issue in the browser; nothing is sent, the user submits it there (app/BugReport.h)
    makeAction(help, "report_bug", T("Fehler melden…"), QKeySequence(),
               [] { QDesktopServices::openUrl(BugReport::issueUrl(BugReport::collect())); });
    // What schneidi sends where (app/PrivacyNotice.h, the same as PRIVACY.md)
    makeAction(help, "privacy", T("Datenschutz…"), QKeySequence(), [this] { PrivacyNotice::show(this); });
    setupTours(help); // Help › Tours
    // Practice keys (0.20): a quiet card, not modal; it takes the keys only while it has the focus
    makeAction(help, "key_trainer", T("Tasten üben"), QKeySequence(), [this] {
        if (!m_keyTrainer) {
            m_keyTrainer = new KeyTrainer(this);
            m_keyTrainer->adjustSize();
            const QPoint at = mapToGlobal(QPoint(width() - m_keyTrainer->width() - 40, 80));
            m_keyTrainer->move(at);
        }
        m_keyTrainer->show();
        m_keyTrainer->raise();
        m_keyTrainer->activateWindow();
        m_keyTrainer->setFocus();
    });

    // Keys of panels (scope): only while the panel has the focus, there before the window's keys (Delete)
    InputBindings::instance().registerAction(m_transcript->cutAction(), "transcript_cut", T("Transkript"),
                                             QKeySequence(Qt::Key_Delete), "transcript", QKeySequence(Qt::Key_Backspace));
    // Media Pool keys: only while their widget has the focus, there they win over the window's keys (Delete in the bin
    // list removes the bin, never timeline clips)
    for (const MediaPool::KeyAction& k : m_mediaPool->keyActions())
        InputBindings::instance().registerScopedAction(k.action, k.id, T("Medienpool"), k.defaultKey, k.scope,
                                                       k.defaultKey2);
    // Panel keys: only while the panel has the focus, there they win over the window's (InputBindings::registerPanelAction)
    InputBindings::instance().registerPanelAction(m_deliver->queuePanel()->deleteAction(), "render_queue_delete",
                                                  T("Render-Warteschlange"), "render_queue", QKeySequence(Qt::Key_Delete),
                                                  QKeySequence(Qt::Key_Backspace));
    // Panels with items of their own: the keys that remove timeline clips do nothing there (Delete on a Media Pool
    // clip, an effect, a Media Storage file, in the transcript, on a render job or an export check never deletes the
    // clips selected in the timeline)
    const QStringList removing{"delete", "delete_alt", "ripple_delete", "ripple_delete_alt", "cut"};
    for (QWidget* panel : std::initializer_list<QWidget*>{m_mediaPool, m_storage, m_effects, m_transcript, m_deliver,
                                                          m_deliver->queuePanel()})
        InputBindings::instance().shieldWindowKeys(panel, removing);

    // The Regie page's lists (built later, MainWindow::ensureDirectPage): Delete takes a suggestion / a material clip
    // out of its list; registered now so that the key bindings dialog lists them from the start
    m_directRemoveSuggestion = new QAction(T("Vorschlag entfernen"), this);
    m_directRemoveMaterial = new QAction(T("Aus dem Material nehmen"), this);
    InputBindings::instance().registerPanelAction(m_directRemoveSuggestion, "direct_remove_suggestion", T("Regie"),
                                                  "direct_suggestions", QKeySequence(Qt::Key_Delete),
                                                  QKeySequence(Qt::Key_Backspace));
    InputBindings::instance().registerPanelAction(m_directRemoveMaterial, "direct_remove_material", T("Regie"),
                                                  "direct_material", QKeySequence(Qt::Key_Delete),
                                                  QKeySequence(Qt::Key_Backspace));
    // Regie as the start page: the page was built already (buildLayout -> showStartPage, before this): hand them in now
    if (m_directPage) {
        m_directPage->suggestions()->setRemoveAction(m_directRemoveSuggestion);
        m_directPage->material()->setRemoveAction(m_directRemoveMaterial);
    }

    InputBindings::instance().saveIfIncomplete();
}

void MainWindow::editBrandKit()
{
    const BrandKit opened = Brand::global();
    BrandKitDialog dlg(opened, m_project->brand(), this);
    if (dlg.exec() != QDialog::Accepted) return;
    // Only what the user changed, onto the kit as it is now (an AI's `brand set` meanwhile keeps its fields)
    QString err;
    if (!Brand::changeGlobal(opened, dlg.global(), &err)) QMessageBox::warning(this, T("Branding"), err);
    // The project's own kit (changed: set + applied as one step) or the global one applied
    if (dlg.project() != m_project->brand()) m_editor->setProjectBrand(dlg.project());
    else m_editor->applyBrand();
}

bool MainWindow::escapeToFocusedField()
{
    QWidget* f = QApplication::focusWidget();
    if (!f || f->window() != this) return false;
    auto* combo = qobject_cast<QComboBox*>(f);
    const bool field = qobject_cast<QLineEdit*>(f) || qobject_cast<QAbstractSpinBox*>(f) || qobject_cast<QTextEdit*>(f)
                       || qobject_cast<QPlainTextEdit*>(f) || (combo && combo->isEditable());
    if (!field) return false;
    // The field's own Esc first (ScrubField: back to the value before typing), then the focus leaves it. Sending a
    // key press runs the shortcut map again: the painting Esc is off meanwhile, or it would come back here
    const bool drawEscape = m_drawEscape && m_drawEscape->isEnabled();
    if (drawEscape) m_drawEscape->setEnabled(false);
    QKeyEvent press(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QCoreApplication::sendEvent(f, &press);
    if (drawEscape) m_drawEscape->setEnabled(true);
    if (f->hasFocus()) f->clearFocus();
    return true;
}
