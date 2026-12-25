// SPDX-License-Identifier: AGPL-3.0-only
// MainWindow: settings of the app (File › Settings…) and applying them
#include "app/MainWindow.h"

#include <QSettings>

#include "app/AiChat.h"
#include "app/AiChatPanel.h"
#include "app/AiKeys.h"
#include "app/AiLog.h"
#include "app/AiSettingsPage.h"
#include "core/AiMemory.h"
#include "app/DesignDialog.h"
#include "app/KeyBindingsDialog.h"
#include "app/SettingsDialog.h"
#include "app/TimelineSettingsPage.h"
#include "core/Project.h"
#include "core/Vocabulary.h"
#include "ui/comp/CompShared.h"
#include "app/StartTemplatesPage.h"
#include "app/Theme.h"
#include "app/UiScale.h"
#include "ui/touch/Touch.h"
#include "app/UpdateCheck.h"
#include "app/VoiceoverRecorder.h"
#include "engine/Engine.h"
#include "core/I18n.h"
#include "core/StartTemplates.h"
#include "core/Voiceover.h"
#include "engine/Background.h"
#include "engine/ReadPace.h"
#include "ui/DeliverPanel.h"
#include "ui/RenderQueuePanel.h"
#include "ui/timeline/TimelineOptions.h"
#include "ui/timeline/TimelinePanel.h"
#include "ui/timeline/TimelineView.h"
#include "ui/MediaPool.h"
#include "ui/Inspector.h"
#include "ui/Viewer.h"
#include "ui/studio/StudioPage.h"
#include "ui/studio/StudioTracks.h"
#include "ui/timeline/TimelineOverview.h"

#include <QCoreApplication>
#include <QDesktopServices>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QStatusBar>
#include <QScopedValueRollback>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <algorithm>

void MainWindow::prepareSettingsDialog(SettingsDialog& dlg)
{
    dlg.aiPage()->setClaudeSetup(m_claudeSetup);
    dlg.aiPage()->addChatSection(m_aiKeys.get());
    // The design is saved by its own dialog; it is applied once the settings close (OK or not: it was chosen there)
    connect(&dlg, &SettingsDialog::designRequested, this, [&dlg] { DesignDialog(&dlg).exec(); });
    connect(&dlg, &SettingsDialog::keyBindingsRequested, this, [&dlg] { KeyBindingsDialog(&dlg).exec(); });
    StartTemplatesPage* templates = dlg.startTemplatesPage();
    connect(templates, &StartTemplatesPage::saveRequested, this, [this, &dlg, templates] {
        bool madeDefault = false;
        const QString id = saveStartTemplate(&dlg, &madeDefault);
        if (!id.isEmpty()) templates->reload(madeDefault ? id : QString());
    });
    dlg.setPreviewProject(m_engine->frameSize());
    // The start page: the shown pages (and the chosen one, also when hidden: it says what is saved)
    {
        QVector<QPair<QString, QString>> pages;
        for (Page p : allPages())
            if (!isPageHidden(p) || pageId(p) == startPage()) pages.append({pageId(p), pageTitle(p)});
        dlg.setStartPages(pages, startPage());
    }
}

void MainWindow::settingsDialog(int tab, const QString& focus)
{
    SettingsDialog dlg(m_aiSettings, this);
    dlg.showTab(tab == 1   ? SettingsDialog::Tab::Ai
                : tab == 2 ? SettingsDialog::Tab::Templates
                : tab == 3 ? SettingsDialog::Tab::Timeline
                           : SettingsDialog::Tab::General);
    prepareSettingsDialog(dlg);
    // A phone: the dialog is the app window's size (its own size reached past the screen, OK out of sight)
    if (m_phone) dlg.fitScreen(QRect(mapToGlobal(QPoint(0, 0)), size()));
    if (!focus.isEmpty()) QTimer::singleShot(0, &dlg, [&dlg, focus] { dlg.focusField(focus); });
    // While it is open the AI changes no setting: OK would put the dialog's older values back over it (applySetting)
    const QScopedValueRollback<bool> open(m_settingsOpen, true);
    if (dlg.exec() != QDialog::Accepted) {
        if (Theme::changed()) applyLookChange(); // a design chosen in its dialog meanwhile
        return;
    }
    applySettingsDialog(dlg);
}

void MainWindow::applySettingsDialog(SettingsDialog& dlg)
{
    StartTemplatesPage* templates = dlg.startTemplatesPage();
    if (!dlg.startPage().isEmpty()) setStartPage(dlg.startPage()); // test runs: not saved (setStartPage)
    // Start templates: the template new projects start with, whether New Project asks (test runs keep the settings)
    if (!m_autosaveDisabled) {
        StartTemplates::setDefaultId(templates->defaultId());
        StartTemplates::setAskOnNew(templates->askOnNew());
    }
    if (QString error; !dlg.aiPage()->applyChatKey(&error))
        QMessageBox::warning(this, T("Einstellungen"), T("Schlüssel nicht gespeichert: %1").arg(error));
    setAiSettings(dlg.aiSettings());
    if (dlg.aiPage()->adaptChanged()) setAdaptToMe(dlg.aiPage()->adaptToMe());
    if (dlg.updateHint() != UpdateCheck::enabled() && !m_autosaveDisabled) UpdateCheck::setEnabled(dlg.updateHint());
    if (!m_autosaveDisabled
        && (dlg.ownProjectFolder() != SettingsDialog::storedOwnFolder()
            || (dlg.ownProjectFolder() && dlg.projectFolder() != SettingsDialog::storedFolder())))
        SettingsDialog::store(dlg.ownProjectFolder(), dlg.projectFolder());
    // The backup's interval: from now on (a test run has no backup and keeps the setting)
    if (!m_autosaveDisabled && dlg.autosaveSeconds() != SettingsDialog::storedAutosaveSeconds()) {
        SettingsDialog::setStoredAutosaveSeconds(dlg.autosaveSeconds());
        m_autosaveTimer->start(SettingsDialog::storedAutosaveSeconds() * 1000);
    }
    if (!m_autosaveDisabled && dlg.autoLinkNodes() != CompUi::autoLink()) CompUi::setAutoLink(dlg.autoLinkNodes());
    // Timeline tab: the timelines read the choices from the settings when they need them (no restart), so storing
    // is applying. A test run (disableAutosave) must not write the user's settings: there the tab is NOT applied
    // (unlike the other tabs, which apply without saving); tests set TimelineOptions themselves
    const bool magneticWas = m_timeline->view()->magneticMain();
    const TimelineOptions::TrackHeight heightWas = TimelineOptions::trackHeight();
    if (!m_autosaveDisabled) dlg.timelinePage()->store();
    // Another track height chosen: the tracks take it now (the same choice again leaves the user's wheel heights)
    if (TimelineOptions::trackHeight() != heightWas) setTrackHeightStep(TimelineOptions::trackHeight());
    applyTimelineOptions();
    setSecondScreenMode(dlg.secondScreenMode());
    for (const auto target : {PreviewResolution::Target::Viewer, PreviewResolution::Target::Monitor})
        setPreviewResolution(target, dlg.previewResolution(target));
    if (!m_autosaveDisabled && dlg.proxyImportRule() != ProxyManager::importRule())
        ProxyManager::setImportRule(dlg.proxyImportRule());
    if (!m_autosaveDisabled && dlg.proxyQuality() != ProxyManager::quality()) setProxyQuality(dlg.proxyQuality());
    if (!m_autosaveDisabled && dlg.proxyEncoder() != ProxyManager::encoder())
        ProxyManager::setEncoder(dlg.proxyEncoder());
    if (!m_autosaveDisabled && dlg.audioOutput() != Engine::audioOutput()) m_engine->setAudioOutput(dlg.audioOutput());
    if (!m_autosaveDisabled && dlg.audioInput() != Voiceover::Settings::load().input) {
        VoiceoverRecorder::setInput(dlg.audioInput());
        if (m_voiceover) m_voiceover->inputChanged(); // the armed track's meter listens to the new one
    }
    if (dlg.backgroundThreads() != Background::chosenThreads() && !m_autosaveDisabled)
        Background::setChosenThreads(dlg.backgroundThreads()); // takes effect with the next job
    if (!m_autosaveDisabled && dlg.readLimit() != ReadPace::limit()) ReadPace::saveLimit(dlg.readLimit()); // at once
    // Interface size: after a restart (asked below, with the language's question when that changed too)
    const bool scaleChanged = dlg.uiScale() != UiScale::saved() && !m_autosaveDisabled;
    if (scaleChanged) {
        UiScale::setSaved(dlg.uiScale());
        UiScale::setAsked(); // chosen by hand: the 4K offer never comes
        if (m_scaleBar) m_scaleBar->hide(); // nor stays open to overwrite the choice
    }
    // Touch mode: after a restart too (the theme's sizes are set at the start)
    const bool touchChanged = dlg.touchMode() != Touch::savedMode() && !m_autosaveDisabled;
    if (touchChanged) Touch::setSavedMode(dlg.touchMode());
    // Layout form: at once (the same widgets move)
    const bool phoneChanged = dlg.phoneLayout() != SettingsDialog::savedPhoneLayout() && !m_autosaveDisabled;
    if (phoneChanged) SettingsDialog::setSavedPhoneLayout(dlg.phoneLayout());
    if (!m_autosaveDisabled) {
        QSettings().setValue("ui/reduceMotion", dlg.reduceMotion());
        QSettings().setValue("timeline/centerPlayhead", dlg.centerPlayhead());
        QSettings().setValue("timeline/magneticMain", dlg.magneticMain());
        QSettings().setValue("timeline/clipDrag", dlg.clipDrag());
        QSettings().setValue("timeline/momentum", dlg.timelineMomentum());
        Vocabulary::setStored(dlg.vocabulary());
        Vocabulary::setGameTermsOn(dlg.gameTerms());
        Vocabulary::setCaptionsCheckOn(dlg.captionsCheck());
    }
    applyCenterPlayhead();
    // The magnetic main track switched on here: V1's gaps close at once, as with its switch (setMagneticMainByUser)
    if (!magneticWas && m_timeline->view()->magneticMain()) {
        m_timeline->view()->setMagneticMain(false);
        setMagneticMainByUser(true);
    }
    if (phoneChanged) checkLayoutForm();
    // Language like from the menu (Workspace › Language) and the design: at once (applyLookChange, after this dialog
    // is gone); test runs keep the language setting
    const QString lang = dlg.language();
    if (lang != I18n::language() && !m_autosaveDisabled) I18n::setLanguage(lang);
    applyLookChange(); // (nothing when neither changed)
    // The interface size and the touch mode need a restart: one that comes back as it was (restartRestoring). The
    // user's QT_SCALE_FACTOR wins: no restart helps
    if (scaleChanged && UiScale::userFactor().isEmpty()) offerScaleRestart();
    else if (touchChanged && Touch::decideMode() != Touch::modeActive())
        offerRestart(T("Der Touch-Modus ändert sich nach dem Neustart von schneidi."), T("Jetzt neu starten"),
                     T("Später"));
}

void MainWindow::offerScaleRestart()
{
    QMessageBox box(QMessageBox::Question, "schneidi",
                    T("Die Größe der Oberfläche ändert sich nach einem Neustart von schneidi. Das Projekt und die "
                      "Ansicht kommen danach so zurück, wie sie jetzt sind."),
                    QMessageBox::NoButton, this);
    QPushButton* now = box.addButton(T("Jetzt neu starten"), QMessageBox::AcceptRole);
    box.setDefaultButton(box.addButton(T("Später"), QMessageBox::RejectRole));
    box.exec();
    if (box.clickedButton() == now) restartRestoring();
}

void MainWindow::applyTimelineOptions()
{
    TimelineOptions::applyEditDefaults(); // still and transition lengths for the core
    if (!m_autosaveDisabled) { // (a test run keeps its own choice: the settings were not stored)
        m_engine->setScrubAudio(TimelineOptions::scrubAudio());
        if (m_scrubAudioAction) m_scrubAudioAction->setChecked(TimelineOptions::scrubAudio());
    }
    updateStepTexts();
    m_applyLoop(); // without a range: the whole timeline or nothing
    m_timeline->view()->update();
    m_timeline->overview()->update();
    if (m_studioPage) m_studioPage->tracks()->update();
    // The time format, at once wherever a time stands still on screen
    m_viewer->refreshTimeDisplay();
    m_mediaPool->refreshTimes();
    m_inspector->refreshTimes();
    if (m_deliver) m_deliver->refreshTimes();
}

void MainWindow::setTrackHeightStep(TimelineOptions::TrackHeight height)
{
    TimelineView* tv = m_timeline->view();
    tv->setTrackHeights(TimelineOptions::videoTrackHeight(height), TimelineOptions::audioTrackHeight(height));
    emit tv->trackHeightsChanged();
}

void MainWindow::setProxyQuality(ProxyManager::Quality quality)
{
    // The project's files with a proxy of the old quality: offered to be made again (otherwise the preview plays
    // their originals until proxies are made by hand)
    QStringList files;
    for (const MediaInfo& m : m_project->media()) files << m.path;
    QStringList had = ProxyManager::withProxy(files, ProxyManager::maxSize());
    // … without those that have one at the new size already (switching back), nor when proxies are off
    for (const QString& p : ProxyManager::withProxy(had, ProxyManager::maxSizeOf(quality))) had.removeAll(p);
    ProxyManager* proxies = m_engine->proxies();
    proxies->setQuality(quality);
    if (had.isEmpty() || !proxies->enabled()) return;
    const QString count = had.size() == 1 ? T("Eine Datei dieses Projekts hat Proxy-Medien in der alten Qualität.")
                                          : T("%1 Dateien dieses Projekts haben Proxy-Medien in der alten Qualität.")
                                                .arg(had.size());
    const QString text = count + " "
                         + T("Jetzt neu erzeugen (Qualität: %1)?").arg(ProxyManager::qualityLabel(quality)) + "\n\n"
                         + T("Die alten Dateien bleiben, bis du sie unter Wiedergabe › Proxy-Medien aufräumen… löschst.");
    if (QMessageBox::question(this, T("Proxy-Qualität"), text) == QMessageBox::Yes) proxies->generate(had);
}

void MainWindow::setAiSettings(const AiSettings& s)
{
    const AiSettings before = m_aiSettings;
    m_aiSettings = s;
    if (!m_autosaveDisabled && s != before) s.save(); // test runs leave the user's settings alone
    applyAiMarkStyle();
    m_aiLog->setLimit(s.logLength);
    if (m_chat) m_chat->setCompact(s.compact);
    if (m_liveIdleLimit && s.releaseMinutes != before.releaseMinutes) m_liveIdleLimit(s.releaseMinutes * 60 * 1000);
    // AI connections switched off/on in the settings ("Disconnect" in the indicator is only for this session)
    if (s.liveAllowed != before.liveAllowed) {
        m_liveRefused = false;
        if (s.liveAllowed) {
            if (m_liveAllow) m_liveAllow();
        } else if (m_liveDisconnect) {
            m_liveDisconnect(liveOffReason());
        }
    }
    updateLiveIndicator();
    updateChatPanel();
}

void MainWindow::setAdaptToMe(bool on)
{
    if (!m_autosaveDisabled) AiMemory::setAdaptEnabled(on);
    if (m_chatPanel) m_chatPanel->setAdaptEnabled(on);
    if (m_chat && !m_chat->history().isEmpty()) {
        m_chat->refreshSystemPrompt();
        const QString now = AiMemory::prompt(m_chat->compact() ? AiChat::kCompactMemory : 0);
        m_chat->addNote("the user changed 'Adapt the AI to me'; this replaces what you were told about rules and "
                        "notes before:\n"
                        + (now.isEmpty() ? QString("(none)") : now));
    }
}

void MainWindow::applyAiMarkStyle()
{
    const AiSettings& s = m_aiSettings;
    m_timeline->view()->setAiMarkStyle({s.highlight, s.color, s.highlightMs, s.distinguish});
}

// ---------- Update hint ----------

QWidget* MainWindow::buildUpdateBar()
{
    // Unobtrusive: a thin bar under the top bar, nothing modal (like the hint above the picture)
    m_updateBar = new QWidget;
    m_updateBar->setObjectName("update_bar");
    m_updateBar->setAttribute(Qt::WA_StyledBackground);
    m_updateBar->setStyleSheet(QString("#update_bar { background: %1; border-bottom: 1px solid %2; }")
                                   .arg(Theme::mix(Theme::panel, Theme::primary, 0.18).name(), Theme::border.name()));
    auto* lay = new QHBoxLayout(m_updateBar);
    lay->setContentsMargins(10, 2, 6, 2);
    lay->setSpacing(6);
    m_updateText = new QLabel;
    m_updateText->setStyleSheet(QString("color: %1;").arg(Theme::text.name()));
    lay->addWidget(m_updateText, 1);
    const auto button = [lay](const char* name, const QString& text, const QString& tip) {
        auto* b = new QToolButton;
        b->setObjectName(name);
        b->setText(text);
        b->setToolTip(tip);
        b->setFocusPolicy(Qt::NoFocus);
        lay->addWidget(b);
        return b;
    };
    QToolButton* now = button("update_now", T("Jetzt"), T("Download-Seite öffnen"));
    now->setStyleSheet("QToolButton { font-weight: 600; }");
    QToolButton* later = button("update_later", T("Später"), T("Morgen wieder fragen"));
    QToolButton* never = button("update_never", T("Nicht mehr fragen"),
                                T("Nicht mehr nach Updates suchen (wieder einschalten: Einstellungen › Allgemein)"));
    connect(now, &QToolButton::clicked, this, [this] {
        QDesktopServices::openUrl(m_updatePage);
        m_updateBar->hide();
    });
    connect(later, &QToolButton::clicked, m_updateBar, &QWidget::hide); // the daily check asks again
    connect(never, &QToolButton::clicked, this, [this] {
        if (!m_autosaveDisabled) UpdateCheck::setEnabled(false); // test runs leave the setting alone
        m_updateBar->hide();
        statusBar()->showMessage(T("Update-Hinweis aus. Wieder einschalten: Datei › Einstellungen › Allgemein."), 8000);
    });
    m_updateBar->hide();

    if (!m_updates) m_updates = new UpdateCheck(this); // (lives as long as the window: rebuildUi makes only the bar again)
    connect(m_updates, &UpdateCheck::newer, m_ui, [this](const UpdateCheck::Release& r, const QString& current) {
        m_updatePage = r.page;
        m_updateNews = {r.version, current};
        m_updateText->setText(T("schneidi %1 ist da (du hast %2).").arg(r.version, current));
        m_updateBar->show();
    });
    return m_updateBar;
}

void MainWindow::offerUiScale(double factor)
{
    // Like the update hint: a thin bar, nothing modal; nothing changes unless "Larger" is clicked. Asked once: either
    // answer is kept (a bar left open asks again at the next start)
    if (m_scaleBar || factor <= 0) return;
    m_scaleOffer = factor; // (rebuildUi shows the bar again while it is open)
    m_scaleBar = new QWidget;
    m_scaleBar->setObjectName("ui_scale_bar");
    m_scaleBar->setAttribute(Qt::WA_StyledBackground);
    m_scaleBar->setStyleSheet(QString("#ui_scale_bar { background: %1; border-bottom: 1px solid %2; }")
                                  .arg(Theme::mix(Theme::panel, Theme::primary, 0.18).name(), Theme::border.name()));
    auto* lay = new QHBoxLayout(m_scaleBar);
    lay->setContentsMargins(10, 2, 6, 2);
    lay->setSpacing(6);
    const QString percent = QString::number(qRound(factor * 100)) + " %";
    auto* text = new QLabel(T("Dieser Bildschirm hat sehr viele Pixel, schneidi wirkt darauf winzig. Oberfläche auf %1 "
                              "vergrößern?").arg(percent));
    text->setWordWrap(true);
    text->setStyleSheet(QString("color: %1;").arg(Theme::text.name()));
    lay->addWidget(text, 1);
    auto* larger = new QToolButton;
    larger->setObjectName("ui_scale_larger");
    larger->setText(T("Vergrößern (%1)").arg(percent));
    larger->setToolTip(T("Wirkt nach dem Neustart von schneidi. Ändern: Einstellungen › Allgemein › Größe"));
    larger->setFocusPolicy(Qt::NoFocus);
    auto* keep = new QToolButton;
    keep->setObjectName("ui_scale_keep");
    keep->setText(T("So lassen"));
    keep->setToolTip(T("Nicht mehr fragen. Ändern: Einstellungen › Allgemein › Größe"));
    keep->setFocusPolicy(Qt::NoFocus);
    lay->addWidget(larger);
    lay->addWidget(keep);
    connect(larger, &QToolButton::clicked, this, [this, factor] {
        UiScale::setSaved(factor);
        UiScale::setAsked();
        m_scaleBar->hide();
        offerScaleRestart();
    });
    connect(keep, &QToolButton::clicked, this, [this] {
        UiScale::setAsked();
        m_scaleBar->hide();
        statusBar()->showMessage(T("Größe bleibt. Ändern: Einstellungen › Allgemein › Größe."), 8000);
    });
    // Under the top bar and the update hint
    if (auto* root = qobject_cast<QVBoxLayout*>(centralWidget()->layout()))
        root->insertWidget(std::min(2, root->count()), m_scaleBar);
    m_scaleBar->show();
}

void MainWindow::startUpdateCheck()
{
    if (!UpdateCheck::allowedHere() || !UpdateCheck::enabled() || !UpdateCheck::due()) return;
    // A few seconds after the start: opening the project and the first picture come first
    QTimer::singleShot(5000, this, [this] { checkForUpdates(false); });
}

void MainWindow::checkForUpdates(bool manual)
{
    if (m_updates->running()) return;
    // The answers of this check only (an earlier manual one must not open its message box again)
    auto* once = new QObject(this);
    const auto message = [this](QMessageBox::Icon icon, const QString& text) {
        auto* box = new QMessageBox(icon, T("Nach Updates suchen"), text, QMessageBox::Ok, this);
        box->setObjectName("update_message");
        box->setAttribute(Qt::WA_DeleteOnClose);
        box->open(); // not exec(): nothing waits on it
    };
    connect(m_updates, &UpdateCheck::newer, once, [this, manual, once] {
        if (!manual && !m_autosaveDisabled) UpdateCheck::markChecked();
        once->deleteLater();
    });
    connect(m_updates, &UpdateCheck::upToDate, once, [this, manual, once, message](const QString& current) {
        if (!manual && !m_autosaveDisabled) UpdateCheck::markChecked();
        if (manual) message(QMessageBox::Information, T("schneidi ist aktuell (%1).").arg(current));
        once->deleteLater();
    });
    // Automatic: silent (no network is normal), the next start tries again
    connect(m_updates, &UpdateCheck::failed, once, [manual, once, message](const QString& error) {
        if (manual) message(QMessageBox::Warning, T("Suche fehlgeschlagen: %1").arg(error));
        once->deleteLater();
    });
    m_updates->check(UpdateCheck::runningVersion(QCoreApplication::applicationVersion()));
}
