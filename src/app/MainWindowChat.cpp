// SPDX-License-Identifier: AGPL-3.0-only
// MainWindow: the AI chat panel (app/AiChat.h, app/AiChatPanel.h): placing it beside the pages, the provider and its
// key, the privacy notice, and the review mode (the changes of a request become one undo step or go back)
#include "app/MainWindow.h"
#include "app/PrivacyNotice.h"

#include "app/AiChat.h"
#include "app/AiChatPanel.h"
#include "app/AiChatVoice.h"
#include "app/AiKeys.h"
#include "app/AiMemoryDialog.h"
#include "app/ExtensionsDialog.h"
#include "app/McpClient.h"
#include "app/ToolErrors.h"
#include "app/VoiceoverRecorder.h"
#include "core/I18n.h"
#include "core/Relink.h"
#include "core/Project.h"
#include "engine/Extensions.h"
#include "ui/FullScreenViewer.h"
#include "ui/PreviewOutput.h"
#include "ui/ScopesPanel.h"

#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMessageBox>
#include <QPointer>
#include <QSettings>
#include <QSplitter>
#include <QStatusBar>
#include <QStackedWidget>
#include <QTimer>
#include <QToolButton>
#include <QUndoStack>
#if defined(Q_OS_ANDROID) && QT_CONFIG(permissions)
#include <QCoreApplication>
#include <QPermission>
#endif
#include <algorithm>

namespace {

// The model answers in the language of the interface
QString languageName(const QString& code)
{
    const QString name = code == "en" ? QStringLiteral("English") : I18n::englishName(code);
    return name.isEmpty() || name == "C" ? QStringLiteral("English") : name;
}

constexpr int kChatWidth = 380;

} // namespace

MainWindow::~MainWindow()
{
    // The project is a child QObject and dies only in ~QWidget, after this destructor: clearing its undo stack there
    // emits indexChanged into our slots (chatUndoChanged …) on a half-destroyed window (UBSan "downcast", clang)
    // Both histories: during a tour the user's one is aside and still connected
    m_project->undoStack()->blockSignals(true);
    m_project->ownUndoStack()->blockSignals(true);
    m_project->blockSignals(true);
    if (m_relinkJob) m_relinkJob->cancel = true; // a search for moved files ends soon (its result is dropped)
    if (m_collectJob) m_collectJob->cancel = true; // a collect stops and removes its copies
    cancelSubtitleTranslate();
    cancelSubtitleDub(true);
    if (m_chatPanel) m_chatPanel->cancelVoiceInput();
    delete std::exchange(m_ui, nullptr); // the UI's connections to the engine and the model end before the widgets go
    delete m_fullScreen; // a window without a parent (FullScreenViewer.h)
    delete m_output;     // its window has no parent either
    if (m_scopesWindow) {
        m_scopesWindow->setClosingForHost(true);
        delete m_scopesWindow.data();
    }
}

void MainWindow::buildChat()
{
    // (m_chat and m_aiKeys live as long as the window: MainWindow's constructor)
    // Plans belong to the project they were made on: another one opened, their cards cannot run any more
    // (Not when a tour trades the user's project for its practice project and back: the plans are still the user's)
    connect(m_project, &Project::loaded, m_ui, [this] {
        // An analysis of a clip of the old project would cut a clip with the same id in the new one (release review
        // 30.11.): ended, also when a tour swaps projects (its result would land in the practice project)
        cancelScenes();
        cancelSpeakerCuts();
        if (m_tourSwap) return;
        cancelSubtitleTranslate();
        cancelSubtitleDub(false);
        m_chat->stopPlans(T("Nicht mehr gültig: ein anderes Projekt wurde geöffnet."));
        // A review counts undo steps of the project it started on: the loaded one has another history, accept and
        // discard would combine or undo the wrong steps. Nothing to review any more.
        if (m_review.pending) m_chatPanel->hideApproval();
        m_review = {};
    });
    m_chat->setLanguage(languageName(I18n::language()));
    m_chat->setCompact(m_aiSettings.compact);
    m_chatPanel = new AiChatPanel(m_chat, m_chatSplit); // right in its splitter (placeChat orders it)
    m_chatPanel->setKeyHint([this](const QString& provider) { return chatKeyHint(provider); });
    m_chatPanel->setSender([this](const QString& text) { return sendChat(text); });
    m_chatPanel->setVoiceOfferExtensions(Extensions::find("whisper") != nullptr);
    {
        QPointer<VoiceoverRecorder> rec(m_voiceover);
        QPointer<MainWindow> win(this);
        AiChatPanel::VoiceRecorder vr;
        vr.start = [win, rec](const QString& wavPath, std::function<void()> onStarted,
                              std::function<void(float)> onLevel, std::function<void(const QString&)> onFailed) {
            if (!rec) {
                if (onFailed) onFailed(T("Kein Eingabegerät verfügbar."));
                return;
            }
#if defined(Q_OS_ANDROID) && QT_CONFIG(permissions)
            const QMicrophonePermission mic;
            if (qApp->checkPermission(mic) != Qt::PermissionStatus::Granted) {
                if (!win) {
                    if (onFailed) onFailed(T("Mikrofonzugriff verweigert – bitte in den Systemeinstellungen erlauben."));
                    return;
                }
                qApp->requestPermission(mic, win.data(),
                                        [rec, wavPath, onStarted = std::move(onStarted), onLevel = std::move(onLevel),
                                         onFailed = std::move(onFailed)](const QPermission& p) mutable {
                                            if (p.status() == Qt::PermissionStatus::Granted && rec)
                                                rec->startClip(wavPath, std::move(onStarted), std::move(onLevel),
                                                               std::move(onFailed));
                                            else if (onFailed)
                                                onFailed(T("Mikrofonzugriff verweigert – bitte in den Systemeinstellungen erlauben."));
                                        });
                return;
            }
#else
            Q_UNUSED(win);
#endif
            rec->startClip(wavPath, std::move(onStarted), std::move(onLevel), std::move(onFailed));
        };
        vr.stop = [rec](std::function<void(bool, const QString&)> onStopped) {
            if (rec) rec->stopClip(std::move(onStopped));
            else if (onStopped) onStopped(false, T("Nichts aufgenommen."));
        };
        vr.cancel = [rec] {
            if (rec) rec->cancelClip();
        };
        m_chatPanel->setVoiceRecorder(std::move(vr));

        auto* voice = new AiChatVoice(m_chatPanel);
        QPointer<AiChatVoice> v(voice);
        AiChatPanel::VoiceTranscriber vt;
        vt.available = [v](const QString& language, QString* missing) { return v && v->available(language, missing); };
        vt.transcribe = [v](const QString& wavPath, const QString& language,
                            std::function<void(bool, const QString&, const QString&)> onFinished) {
            if (v) v->transcribe(wavPath, language, std::move(onFinished));
            else if (onFinished) onFinished(false, {}, T("Spracherkennung fehlgeschlagen."));
        };
        vt.cancel = [v] {
            if (v) v->cancel();
        };
        m_chatPanel->setVoiceTranscriber(std::move(vt));
    }
    m_chatSplit->setChildrenCollapsible(false);
    connect(m_chatSplit, &QSplitter::splitterMoved, this, [this] {
        if (m_autosaveDisabled || m_chatPanel->isHidden()) return; // test runs leave the user's layout alone
        QSettings().setValue("layout/aiChatWidth", m_chatPanel->width());
    });
    placeChat(QSettings().value("panels/aiChatSide").toString() == "left");
}

void MainWindow::setupChat()
{
    connect(m_chatPanel, &AiChatPanel::settingsRequested, this, [this] { settingsDialog(1); });
    m_chat->setProjectRules([this] {
        const QString rules = m_project->aiRules();
        return AiMemory::projectRulesTrusted(rules) ? AiChat::ProjectRules{AiMemory::projectRules(rules), {}}
                                                    : AiChat::ProjectRules{{}, rules};
    });
    connect(m_chatPanel, &AiChatPanel::memoryRequested, this, &MainWindow::editAiMemory);
    connect(m_chatPanel, &AiChatPanel::adaptToggled, this, &MainWindow::setAdaptToMe);
    connect(m_chatPanel, &AiChatPanel::extensionsRequested, this, [this] {
        ExtensionsDialog ext(this);
        ext.exec();
        if (m_chatPanel && !AiChatVoice::pickModel(I18n::installedLanguage()).isEmpty())
            m_chatPanel->clearVoiceMessage();
    });
    connect(m_chatPanel, &AiChatPanel::sideRequested, this, [this](bool left) {
        placeChat(left);
        if (!m_autosaveDisabled) QSettings().setValue("panels/aiChatSide", left ? "left" : "right");
    });
    connect(m_chatPanel, &AiChatPanel::hideRequested, this, [this] { showAiChat(false); });
    // "KI: … · Rückgängig" of a setting the AI changed (MainWindowCommands.cpp)
    connect(m_chatPanel, &AiChatPanel::changeUndoRequested, this, [this](int token) {
        if (token < 0) forgetAiNote(-token);
        else undoCommandChange(token);
    });
    connect(m_chatToggle, &QToolButton::toggled, this, [this](bool on) {
        if (on) QTimer::singleShot(0, this, &MainWindow::applyChatWidth); // after the splitter saw it appear
    });
    connect(m_chatPanel, &AiChatPanel::approved, this, &MainWindow::acceptChatChanges);
    connect(m_chatPanel, &AiChatPanel::discarded, this, &MainWindow::discardChatChanges);
    connect(m_chatPanel, &AiChatPanel::planRun, this, &MainWindow::runChatPlan);
    connect(m_chatPanel, &AiChatPanel::planDiscarded, this, &MainWindow::discardChatPlan);
    connect(m_chatPanel, &AiChatPanel::setupDone, this, [this](const AiChatPanel::SetupChoice& c) {
        AiSettings s = m_aiSettings;
        s.chatProvider = c.provider;
        s.chatAddress = c.address;
        s.chatModels.insert(c.provider, c.model);
        if (!c.key.isEmpty()) {
            QString error;
            if (!m_aiKeys->store(c.provider, c.key, &error)) {
                m_chatPanel->showSetup(true, c.provider, T("Schlüssel nicht gespeichert: %1").arg(error));
                return;
            }
        }
        setAiSettings(s); // also updates the panel
    });
    connect(m_chat, &AiChat::turnFinished, m_ui, [this] { chatTurnFinished(); });
    connect(m_chat, &AiChat::cleared, m_ui, [this] {
        // A new chat while the bar waits: the changes stay (one step each), nothing is thrown away unasked
        if (m_review.pending) m_chatPanel->hideApproval();
        m_review = {};
        m_chatSeen.reset();
    });
    connect(m_project->undoStack(), &QUndoStack::indexChanged, m_ui, [this] { chatUndoChanged(); });
    updateChatPanel();
}

void MainWindow::setAiChatTools(const QStringList& command, const QHash<QString, QString>& environment)
{
    m_chat->setTools(command, environment);
}

void MainWindow::setAiChatOffline(bool on) { m_chat->setOffline(on); }

// "Gemerkt: …" in the chat taken back: the note goes, the model hears it with the next request
void MainWindow::forgetAiNote(int id)
{
    QString err, code;
    if (!AiMemory::removeNote(id, &err, &code) && code != QLatin1String("NOT_FOUND")) {
        statusBar()->showMessage(T("Nicht rückgängig gemacht: %1").arg(err), 6000);
        return;
    }
    m_chat->changeUndone(-id, T("Notiz wieder gelöscht"));
    m_chat->addNote(QString("The user deleted the note [%1] you kept: do not follow it and do not keep it again.").arg(id));
}

void MainWindow::editAiMemory()
{
    AiMemoryDialog dlg(m_project->aiRules(), this);
    // The project's rules: one undo step; the chat hears them with its next request (AiChat::setProjectRules)
    if (dlg.exec() == QDialog::Accepted) m_project->setAiRules(dlg.projectRules());
    // Its line in the chat is done when nothing waits any more (a newer suggestion came meanwhile: that line stays)
    if (m_chat && AiMemory::suggestedRules().isEmpty()) {
        using Suggestion = AiMemoryDialog::Suggestion;
        const Suggestion done = dlg.result() == QDialog::Accepted ? dlg.suggestion() : Suggestion::None;
        m_chat->changeUndone(AiChat::kSuggestion, done == Suggestion::Taken       ? T("Vorschlag zu den Regeln hinzugefügt")
                                                  : done == Suggestion::Discarded ? T("Vorschlag verworfen")
                                                                                  : T("Vorschlag schon erledigt"));
        if (done == Suggestion::Discarded && !m_chat->history().isEmpty())
            m_chat->addNote("the user discarded the rules you suggested: do not follow them and do not suggest them again unasked");
    }
    // The instructions of a running chat stay as they are (providers cache them): it hears the new state as a note
    if (!dlg.changed() || !m_chat || m_chat->history().isEmpty()) return;
    const QString now = AiMemory::prompt(m_chat->compact() ? AiChat::kCompactMemory : 0);
    m_chat->addNote("the user changed their rules and notes for AIs; this replaces what you were told about them before:\n"
                    + (now.isEmpty() ? QString("(none)") : now));
}

void MainWindow::showAiChat(bool on)
{
    if (m_chatToggle->isChecked() != on) m_chatToggle->setChecked(on); // shows/hides the panel, remembered
}

void MainWindow::toggleChatVoice()
{
    if (!m_chatPanel) return;
    showAiChat(true);
    if (!m_chatPanel->setupShown()) m_chatPanel->toggleVoiceInput();
}

void MainWindow::placeChat(bool left)
{
    if (m_phone) return; // the chat is the phone sheet's
    m_chatSplit->insertWidget(left ? 0 : 1, m_chatPanel);
    m_chatSplit->setStretchFactor(m_chatSplit->indexOf(m_pages), 1);
    m_chatSplit->setStretchFactor(m_chatSplit->indexOf(m_chatPanel), 0);
    applyChatWidth();
    m_chatPanel->setDockedLeft(left);
    // The button sits on the panel's side of the top bar, next to Effects or Transcript (as in buildTopBar)
    if (m_topBarLayout && m_chatToggle) {
        m_topBarLayout->removeWidget(m_chatToggle);
        const int next = m_topBarLayout->indexOf(left ? m_effectsToggle : m_transcriptToggle);
        m_topBarLayout->insertWidget(left ? next + 1 : next, m_chatToggle);
    }
}

void MainWindow::applyChatWidth()
{
    if (m_phone) return;
    // The remembered width (a panel shown again or moved gets it back, the pages the rest)
    const int width = std::max(260, QSettings().value("layout/aiChatWidth", kChatWidth).toInt());
    const int total = std::max(m_chatSplit->width(), width + 600);
    QList<int> sizes;
    for (int i = 0; i < m_chatSplit->count(); ++i) sizes << (m_chatSplit->widget(i) == m_chatPanel ? width : total - width);
    m_chatSplit->setSizes(sizes);
}

QString MainWindow::chatKeyHint(const QString& provider)
{
    for (const QString& var : Ai::keyVariables(provider))
        if (!qEnvironmentVariable(var.toLatin1().constData()).trimmed().isEmpty())
            return T("Schlüssel aus der Umgebungsvariable %1").arg(var);
    const Ai::Company company = Ai::company();
    if (company.found() && !company.key.isEmpty() && (company.provider.isEmpty() || company.provider == provider))
        return T("Schlüssel aus der Firmen-Datei");
    if (m_aiKeys->hasStored(provider)) return T("Schlüssel gespeichert (%1)").arg(m_aiKeys->storeName());
    return {};
}

bool MainWindow::chatSetupNeeded(QString* provider, QString* message)
{
    const Ai::Company company = Ai::company();
    const Ai::Choice c = Ai::choose(m_aiSettings.chatProvider, m_aiSettings.chatAddress, m_aiSettings.chatModels, company);
    const Ai::Preset* p = Ai::preset(c.provider);
    if (provider) *provider = c.provider;
    // Setup when nothing is chosen yet, or the provider needs a key there is none of
    QString text;
    bool setup = !p;
    if (p && p->needsKey && chatKeyHint(c.provider).isEmpty()) {
        setup = true;
        text = T("Für %1 fehlt noch der Schlüssel.").arg(Ai::presetName(c.provider));
    } else if (p && c.address.isEmpty()) {
        setup = true;
        text = T("Bitte die Adresse des Servers angeben.");
    }
    if (message) *message = text;
    return setup;
}

bool MainWindow::chatReady() { return !chatSetupNeeded(); }

void MainWindow::updateChatPanel()
{
    if (!m_chatPanel) return;
    const Ai::Company company = Ai::company();
    const Ai::Choice c = Ai::choose(m_aiSettings.chatProvider, m_aiSettings.chatAddress, m_aiSettings.chatModels, company);
    const Ai::Preset* p = Ai::preset(c.provider);
    m_chatPanel->setProviderText(p ? c.model : QString(),
                                 p ? QString("%1 · %2\n%3").arg(Ai::presetName(c.provider), c.model, c.address) : QString());
    m_chatPanel->setAdaptEnabled(AiMemory::adaptEnabled());
    QString message;
    const bool setup = chatSetupNeeded(nullptr, &message);
    m_chatPanel->showSetup(setup, c.provider.isEmpty() ? QString("claude") : c.provider, message);
    updateDirectWish(); // the Regie page's wish line follows
}

bool MainWindow::chatEndpoint(Ai::Endpoint& e, QString* problem)
{
    const Ai::Company company = Ai::company();
    const Ai::Choice c = Ai::choose(m_aiSettings.chatProvider, m_aiSettings.chatAddress, m_aiSettings.chatModels, company);
    const Ai::Preset* p = Ai::preset(c.provider);
    if (!p) {
        *problem = T("Noch kein Anbieter eingerichtet.");
        return false;
    }
    e.protocol = p->protocol;
    e.provider = c.provider;
    e.address = c.address;
    e.model = c.model;
    if (e.address.isEmpty() || e.model.isEmpty()) {
        *problem = T("Adresse oder Modell fehlt (Einstellungen › KI).");
        return false;
    }
    e.key = m_aiKeys->resolve(c.provider, company).key;
    if (p->needsKey && e.key.isEmpty()) {
        *problem = T("Für %1 fehlt der Schlüssel (Einstellungen › KI).").arg(Ai::presetName(c.provider));
        return false;
    }
    return true;
}

bool MainWindow::sendChat(const QString& text, const QString& note)
{
    if (m_chat->busy() || m_review.pending) return false;
    m_directWishVoid = false; // a new request: what the AI does now counts again on the Regie page
    if (m_chat->offline()) return m_chat->send(text, {}); // says why nothing goes out
    Ai::Endpoint e;
    QString problem;
    if (!chatEndpoint(e, &problem)) {
        m_chat->addError(problem);
        updateChatPanel();
        return false;
    }
    // Before the first message to a cloud provider: what goes there (local servers keep everything here)
    if (!PrivacyNotice::confirmSend(this, e, PrivacyNotice::Use::Chat, !m_autosaveDisabled)) return false;
    if (const QString changes = chatChangesNote(); !changes.isEmpty()) m_chat->addNote(changes);
    if (!note.isEmpty()) m_chat->addNote(note); // last: nothing below refuses the request any more (send checked busy)
    const bool review = m_aiSettings.approval == AiSettings::Approval::Review;
    const AiChat::Mode mode = review ? AiChat::Mode::Review
                              : m_aiSettings.approval == AiSettings::Approval::Plan ? AiChat::Mode::Plan
                                                                                    : AiChat::Mode::Auto;
    if (review) m_review = {true, m_project->undoStack()->index(), false, false};
    if (!m_chat->send(text, e, mode)) {
        m_review = {};
        return false;
    }
    return true;
}

void MainWindow::liveCommandRunning(bool running, bool ownChat)
{
    m_chatCommand = running && ownChat;
    m_liveCommand = running;
}

bool MainWindow::livePlanOnly() const { return m_aiSettings.approval == AiSettings::Approval::Plan; }

// A request that started in review mode is open (also when the setting changed meanwhile)
bool MainWindow::liveReviewOnly() const { return m_review.active; }

void MainWindow::livePlan(const QString& state, const QJsonObject& plan, bool ownChat)
{
    const QString id = plan["id"].toString();
    if (state == "made") {
        if (!ownChat || !m_chat) return; // an AI from outside shows its plan in its own chat
        m_chat->addPlan(plan);
        showAiChat(true);
        return;
    }
    if (!m_chat || m_chat->planEntry(id) < 0) return;
    // Run or dropped by the AI itself (outside plan mode) or by the card: the card shows it
    QVector<int> ran;
    for (const QJsonValue& n : plan["ran"].toArray()) ran << n.toInt();
    m_chat->setPlanState(id, state == "ran" ? AiChat::Entry::State::Done : AiChat::Entry::State::Stopped, ran);
}

void MainWindow::runChatPlan(const QString& id, const QVector<int>& steps)
{
    if (!m_chatRunner || m_chat->busy() || steps.isEmpty() || !m_planPreparing.isEmpty()) return;
    if (!m_chatPlanPreparer) return applyChatPlan(id, steps);
    const bool all = steps.size() == m_chat->entries()[m_chat->planEntry(id)].plan["steps"].toArray().size();
    QJsonArray run;
    for (int n : steps) run << n;
    m_planPreparing = id;
    m_chatPlanPreparer({{"project", "@app"}, {"plan_id", id}, {"run", all ? QJsonValue("all") : QJsonValue(run)}},
                       [guard = QPointer<MainWindow>(this), id, steps, project = m_project->generation()] {
                           if (!guard || guard->m_planPreparing != id) return; // discarded meanwhile
                           guard->m_planPreparing.clear();
                           if (guard->m_project->generation() != project) return; // another project: its plans have the same ids
                           guard->applyChatPlan(id, steps);
                       });
}

void MainWindow::applyChatPlan(const QString& id, const QVector<int>& steps)
{
    if (m_chat->planEntry(id) < 0) return; // a new chat meanwhile
    if (m_chat->busy()) { // the card stays
        m_chat->addError(T("Die App führt gerade einen anderen Befehl aus – bitte gleich noch einmal versuchen."));
        return;
    }
    QJsonArray run;
    for (int n : steps) run << n;
    const QJsonObject reply = m_chatRunner("edit", {{"project", "@app"}, {"plan_id", id}, {"run", run}});
    QStringList numbers;
    for (int n : steps) numbers << QString::number(n);
    if (reply["ok"].toBool()) {
        m_chat->setPlanState(id, AiChat::Entry::State::Done, steps);
        rememberChatState(); // the plan's changes are the AI's, not edits of the user
        m_chat->addNote(QString("the user ran steps %1 of plan %2 (one undo step)%3")
                            .arg(numbers.join(", "), id,
                                 steps.size() < m_chat->entries()[m_chat->planEntry(id)].plan["steps"].toArray().size()
                                     ? "; the other steps were left out"
                                     : ""));
        return;
    }
    const QJsonObject error = reply["error"].toObject();
    const QString code = error["code"].toString();
    if (code == "APP_BUSY" || code == "APP_WAITING") { // later again: the card stays (in the user's language)
        m_chat->addError(T("Die App führt gerade einen anderen Befehl aus – bitte gleich noch einmal versuchen."));
        return;
    }
    m_chat->setPlanState(id, AiChat::Entry::State::Failed, {},
                         code == "PLAN_STALE"
                             ? T("Nicht ausgeführt: das Projekt wurde seit dem Plan geändert. Bitte die KI, neu zu planen.")
                         : code == "NOT_FOUND" // expired after a day, or run/discarded elsewhere
                             ? T("Nicht ausgeführt: den Plan gibt es nicht mehr (nach einem Tag abgelaufen oder schon ausgeführt). Bitte die KI, neu zu planen.")
                             : T("Nicht ausgeführt: %1").arg(ToolErrors::text(code, error["message"].toString())));
    m_chat->addNote(QString("plan %1 could not run (%2: %3); nothing of it was changed")
                        .arg(id, code, error["message"].toString()));
}

void MainWindow::discardChatPlan(const QString& id)
{
    if (m_chat->busy()) return;
    // Gone already (expired) or not: nothing of it happens. The app busy with another command: the plan is still
    // there (an AI could run it) - the card stays, the user tries again
    if (m_chatRunner) {
        const QJsonObject reply = m_chatRunner("edit", {{"project", "@app"}, {"plan_id", id}, {"discard", true}});
        const QString code = reply["error"].toObject()["code"].toString();
        if (!reply["ok"].toBool() && (code == "APP_BUSY" || code == "APP_WAITING")) {
            m_chat->addError(T("Die App führt gerade einen anderen Befehl aus – bitte gleich noch einmal versuchen."));
            return;
        }
    }
    if (m_planPreparing == id) m_planPreparing.clear();
    m_chat->setPlanState(id, AiChat::Entry::State::Stopped);
    m_chat->addNote(QString("the user discarded plan %1; nothing of it was run").arg(id));
}

void MainWindow::chatUndoChanged()
{
    // Only the own chat's commands belong to the request; anything else (the user, another AI, opening a project)
    // and the request's changes stay single steps – nothing of the user is ever thrown away
    if (!m_review.active || m_chatCommand) return;
    m_review.broken = true;
    if (!m_review.pending) return;
    m_review = {};
    m_chatPanel->hideApproval();
    m_chat->addNotice(T("Du hast weiterbearbeitet: die Änderungen der KI bleiben als einzelne Rückgängig-Schritte."));
}

void MainWindow::rememberChatState()
{
    m_chatSeen = m_project->timeline();
    m_chatSeenSequence = m_project->currentSequence();
    m_chatSeenProject = m_projectPath;
}

namespace {

// A clip as the chat's AI knows it from `info`, with the values a user changes by hand (place, length, source range,
// volume, fades, speed); by id
QHash<int, QJsonObject> chatClips(const Project& p, const Timeline& tl)
{
    QHash<int, QJsonObject> out;
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (int i = 0; i < tl.tracks(k).size(); ++i)
            for (const Clip& c : tl.tracks(k)[i].clips) {
                QJsonObject o{{"id", c.id}, {"track", trackShortName({k, i})}, {"name", p.clipName(c)},
                              {"start", c.start}, {"end", c.end()}};
                if (c.kind == ClipKind::Media) {
                    o["src_in"] = c.in;
                    o["src_out"] = c.out + 1;
                }
                if (!c.enabled) o["enabled"] = false;
                if (k == TrackKind::Audio && c.volumeDb != 0) o["volume_db"] = c.volumeDb;
                if (c.speed != 1.0) o["speed"] = c.speed;
                if (c.fadeIn) o["fade_in"] = c.fadeIn;
                if (c.fadeOut) o["fade_out"] = c.fadeOut;
                out.insert(c.id, o);
            }
    return out;
}

const Clip* findClip(const Timeline& tl, int id)
{
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (const Track& t : tl.tracks(k))
            for (const Clip& c : t.clips)
                if (c.id == id) return &c;
    return nullptr;
}

} // namespace

QString MainWindow::chatChangesNote() const
{
    if (!m_chatSeen || m_chatSeenProject != m_projectPath) return {};
    if (m_chatSeenSequence != m_project->currentSequence())
        return "since your last answer the user opened another timeline; look at `info` before you edit";
    const Timeline& now = m_project->timeline();
    const QHash<int, QJsonObject> before = chatClips(*m_project, *m_chatSeen), after = chatClips(*m_project, now);
    QJsonArray added, changed, removed;
    QList<int> ids = after.keys();
    std::sort(ids.begin(), ids.end());
    for (int id : ids) {
        const QJsonObject& o = after[id];
        if (!before.contains(id)) {
            added << o;
            continue;
        }
        const QJsonObject& old = before[id];
        QJsonObject was; // the values before, of those that changed
        for (auto it = o.begin(); it != o.end(); ++it)
            if (old.value(it.key()) != it.value()) was[it.key()] = old.contains(it.key()) ? old[it.key()] : QJsonValue();
        for (auto it = old.begin(); it != old.end(); ++it)
            if (!o.contains(it.key())) was[it.key()] = it.value();
        const Clip* a = findClip(*m_chatSeen, id);
        const Clip* b = findClip(now, id);
        const bool other = a && b && !(*a == *b) && was.isEmpty(); // effects, keyframes, transform …
        if (was.isEmpty() && !other) continue;
        QJsonObject c = o;
        if (!was.isEmpty()) c["was"] = was;
        if (other) c["other"] = "effects, keyframes or transform changed";
        changed << c;
    }
    QList<int> gone = before.keys();
    std::sort(gone.begin(), gone.end());
    for (int id : gone)
        if (!after.contains(id))
            removed << QJsonObject{{"id", id}, {"track", before[id]["track"]}, {"name", before[id]["name"]}};
    if (added.isEmpty() && changed.isEmpty() && removed.isEmpty()) return {};
    QJsonObject changes;
    if (!added.isEmpty()) changes["added"] = added;
    if (!changed.isEmpty()) changes["changed"] = changed;
    if (!removed.isEmpty()) changes["removed"] = removed;
    QString list = QString::fromUtf8(QJsonDocument(changes).toJson(QJsonDocument::Compact));
    if (list.size() > 6000) // a big change (a new format touches every clip): the counts, `info` has the rest
        list = QString("%1 clip(s) added, %2 changed, %3 removed - look at `info` before you edit")
                   .arg(added.size()).arg(changed.size()).arg(removed.size());
    return "since your last answer the user changed clips of the open timeline by hand (frames in the project's "
           "rate, `was` = the values before): " + list + ". Build on these changes: keep them when you rework "
           "something.";
}

void MainWindow::chatTurnFinished()
{
    rememberChatState();
    if (m_directWishTurn) directWishDone();
    if (!m_review.active) return;
    if (m_tourSaved.active) { // no review in a tour's practice project: its steps are not the user's
        m_review = {};
        return;
    }
    const int index = m_project->undoStack()->index();
    if (m_review.broken || index <= m_review.start) {
        if (m_review.broken)
            m_chat->addNotice(T("Während der Anfrage wurde das Projekt auch anders bearbeitet: die Änderungen der KI "
                                "bleiben als einzelne Rückgängig-Schritte."));
        m_review = {};
        return;
    }
    m_review.pending = true;
    showAiChat(true);
    m_chatPanel->showApproval(T("Die KI hat das Projekt geändert – zu sehen in Timeline und Vorschau. Übernehmen oder "
                                "verwerfen? Bis dahin wartet sie."));
}

void MainWindow::acceptChatChanges()
{
    if (!m_review.pending || m_tourSaved.active) return; // the undo stack in use is the practice project's
    const int start = m_review.start;
    m_review = {}; // before the undo stack moves
    QString request = m_chat->request().simplified();
    if (request.size() > 40) request = request.left(39) + "…";
    m_project->combineSteps(start, T("KI-Chat: %1").arg(request));
    m_chatPanel->hideApproval();
    m_chat->addNotice(T("Übernommen (ein Rückgängig-Schritt)."));
}

void MainWindow::discardChatChanges()
{
    if (!m_review.pending || m_tourSaved.active) return; // the undo stack in use is the practice project's
    const int start = m_review.start;
    m_review = {};
    m_project->undoStack()->setIndex(start);
    rememberChatState(); // the note below says it; the removed changes are not the user's edits
    m_chatPanel->hideApproval();
    directAiApplyUndone(); // an apply of the AI on the Regie page is gone too: no finish offered for it
    m_chat->addNotice(T("Verworfen: das Projekt ist wieder wie vor der Anfrage."));
    m_chat->addNote("the user discarded all changes of your last request; the project is back as it was before it");
}
