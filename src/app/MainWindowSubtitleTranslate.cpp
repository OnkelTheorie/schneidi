// SPDX-License-Identifier: AGPL-3.0-only
// Subtitle track header › "Übersetzen…" (0.27): small dialog for the target language, then translates the track's cues
// in batches (~40 cues) through the AI provider set up in Settings › KI (AiProvider + AiClient, non-streamed,
// asynchronous so the GUI never blocks). Progress and ✕ cancel live in BackgroundJobs. The result becomes a new
// subtitle track "<old name> (<Sprache>)" in one undo step; the original track stays untouched.
#include "app/MainWindow.h"

#include "app/AiChat.h"
#include "app/AiClient.h"
#include "app/PrivacyNotice.h"
#include "core/Editor.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/SubtitleTranslate.h"
#include "core/Subtitles.h"
#include "ui/BackgroundJobs.h"

#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QLabel>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QStatusBar>
#include <QVBoxLayout>

#include <memory>

namespace {

constexpr const char* kJobId = "subtitle_translate";

QStringList commonTargetLanguages()
{
    return {
        T("Englisch"),      T("Deutsch"),       T("Spanisch"),     T("Französisch"),
        T("Italienisch"),   T("Polnisch"),      T("Russisch"),     T("Türkisch"),
        T("Portugiesisch"), T("Niederländisch"), T("Japanisch"),   T("Chinesisch"),
    };
}

} // namespace

void MainWindow::cancelSubtitleTranslate()
{
    ++m_subtitleTranslateRun;
    if (m_subtitleTranslateCancel) {
        auto cancel = std::move(m_subtitleTranslateCancel);
        m_subtitleTranslateCancel = {};
        cancel();
    }
    if (m_backgroundJobs) m_backgroundJobs->removeJob(kJobId);
}

void MainWindow::translateSubtitleTrack(int trackIndex)
{
    const QString title = T("Untertitel übersetzen");
    const Timeline& tl = m_project->timeline();
    if (trackIndex < 0 || trackIndex >= tl.subtitles.size()) return;
    const SubtitleTrack source = tl.subtitles[trackIndex];
    if (source.cues.isEmpty()) {
        QMessageBox::information(this, title, T("Diese Untertitelspur hat keine Einträge."));
        return;
    }

    Ai::Endpoint endpoint;
    QString problem;
    if (!chatEndpoint(endpoint, &problem)) {
        QMessageBox box(QMessageBox::Information, title,
                        T("Zum Übersetzen wird ein KI-Anbieter benötigt.\n\n%1\nRichte einen Anbieter unter "
                          "Einstellungen › KI ein.")
                            .arg(problem),
                        QMessageBox::NoButton, this);
        box.setObjectName("subtitleTranslateNoProvider");
        QPushButton* openSettings = box.addButton(T("Einstellungen › KI"), QMessageBox::AcceptRole);
        box.addButton(T("Schließen"), QMessageBox::RejectRole);
        box.exec();
        if (box.clickedButton() == openSettings) settingsDialog(1);
        return;
    }

    const QString oldName = subtitleTrackDisplayName(source, trackIndex);
    QDialog dialog(this);
    dialog.setObjectName("subtitleTranslateDialog");
    dialog.setWindowTitle(title);
    auto* lay = new QVBoxLayout(&dialog);
    auto* info = new QLabel(T("%1 · %2 Untertitel").arg(oldName).arg(source.cues.size()));
    info->setObjectName("subtitleTranslateInfo");
    lay->addWidget(info);
    lay->addWidget(new QLabel(T("Zielsprache:")));
    auto* combo = new QComboBox;
    combo->setObjectName("subtitleTranslateLanguage");
    combo->setEditable(true);
    combo->addItems(commonTargetLanguages());
    combo->setCurrentIndex(0);
    lay->addWidget(combo);
    auto* hint = new QLabel(T("Die ursprüngliche Spur bleibt unverändert."));
    hint->setObjectName("hint");
    lay->addWidget(hint);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    QPushButton* ok = buttons->button(QDialogButtonBox::Ok);
    ok->setText(T("Übersetzen"));
    buttons->button(QDialogButtonBox::Cancel)->setText(T("Abbrechen"));
    lay->addWidget(buttons);
    connect(combo, &QComboBox::currentTextChanged, &dialog,
            [ok](const QString& text) { ok->setEnabled(!text.trimmed().isEmpty()); });
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    if (dialog.exec() != QDialog::Accepted) return;

    const QString language = combo->currentText().simplified();
    if (language.isEmpty()) return;

    if (m_chat && m_chat->offline()) {
        statusBar()->showMessage(T("Testlauf: die KI-Übersetzung sendet nichts."), 5000);
        return;
    }
    // Before the first request to a cloud provider: the subtitles' text goes there
    if (!PrivacyNotice::confirmSend(this, endpoint, PrivacyNotice::Use::Subtitles, !m_autosaveDisabled)) return;

    // One translation job at a time: replace any running one cleanly
    cancelSubtitleTranslate();
    const int run = ++m_subtitleTranslateRun;
    const int sequenceId = m_project->currentSequence();
    const int lineChars =
        Subtitles::rulesFor(Subtitles::resolve(Subtitles::CueLength::Auto, m_project->timelineFormat().size())).lineChars;

    struct State {
        SubtitleTrack source;
        QString oldName;
        QString language;
        Ai::Endpoint endpoint;
        QVector<SubtitleTranslate::Batch> batches;
        QStringList translated;
        int batchIndex = 0;
        int sequenceId = 0;
        int lineChars = Subtitles::ReadableRules{}.lineChars;
        QPointer<AiClient> client;
    };
    auto state = std::make_shared<State>();
    state->source = source;
    state->oldName = oldName;
    state->language = language;
    state->endpoint = endpoint;
    state->batches = SubtitleTranslate::batches(source.cues);
    state->translated.reserve(source.cues.size());
    state->sequenceId = sequenceId;
    state->lineChars = lineChars;
    state->client = new AiClient(this);

    const auto cleanupClient = [state] {
        if (!state->client) return;
        AiClient* c = state->client;
        state->client = nullptr;
        c->disconnect();
        c->abort();
        c->deleteLater();
    };
    m_subtitleTranslateCancel = cleanupClient;

    const int totalCues = int(source.cues.size());
    const auto updateProgress = [this, run, state, totalCues, cleanupClient](const QString& detail = {}) {
        if (run != m_subtitleTranslateRun || !m_backgroundJobs) return;
        const int done = int(state->translated.size());
        BackgroundJobs::Job job;
        job.text = T("Untertitel übersetzen (%1) – %2/%3").arg(state->language).arg(done).arg(totalCues);
        job.fraction = state->batches.size() > 1 ? double(done) / std::max(1, totalCues) : -1.0;
        job.toolTip = detail;
        job.cancel = [this, run, cleanupClient] {
            if (run != m_subtitleTranslateRun) return;
            ++m_subtitleTranslateRun;
            m_subtitleTranslateCancel = {};
            cleanupClient();
            if (m_backgroundJobs) m_backgroundJobs->removeJob(kJobId);
            statusBar()->showMessage(T("Übersetzen abgebrochen"), 4000);
        };
        m_backgroundJobs->setJob(kJobId, job);
    };

    auto sendNext = std::make_shared<std::function<void()>>();
    *sendNext = [this, run, state, updateProgress] {
        if (run != m_subtitleTranslateRun || !state->client) return;
        updateProgress();
        const SubtitleTranslate::Batch& batch = state->batches[state->batchIndex];
        Ai::Request req;
        req.model = state->endpoint.model;
        req.provider = state->endpoint.provider;
        req.stream = false;
        req.autoCache = false;
        req.fallbacks = false;
        req.maxTokens = 16384;
        req.system = QStringLiteral("You are a professional subtitle translator. Follow the requested output format strictly.");
        Ai::Message msg;
        msg.role = Ai::Message::Role::User;
        msg.text = SubtitleTranslate::buildRequest(batch.texts, state->language);
        req.messages << msg;
        state->client->send(state->endpoint, req);
    };

    connect(state->client, &AiClient::retrying, this, [updateProgress](int seconds, const QString& why) {
        updateProgress(T("%1 Neuer Versuch in %2 s …").arg(why).arg(seconds));
    });
    connect(state->client, &AiClient::failed, this, [this, run, cleanupClient](const QString& message) {
        if (run != m_subtitleTranslateRun) return;
        m_subtitleTranslateCancel = {};
        cleanupClient();
        if (m_backgroundJobs) m_backgroundJobs->removeJob(kJobId);
        statusBar()->showMessage(T("Untertitel übersetzen fehlgeschlagen: %1").arg(message), 8000);
    });
    connect(state->client, &AiClient::finished, this, [this, run, state, cleanupClient, sendNext](const Ai::Reply& reply) {
        if (run != m_subtitleTranslateRun) return;
        const SubtitleTranslate::Batch& batch = state->batches[state->batchIndex];
        const SubtitleTranslate::ParseResult parsed = SubtitleTranslate::parseReply(reply.text, int(batch.texts.size()));
        if (!parsed.ok()) {
            m_subtitleTranslateCancel = {};
            cleanupClient();
            if (m_backgroundJobs) m_backgroundJobs->removeJob(kJobId);
            statusBar()->showMessage(T("Untertitel übersetzen fehlgeschlagen: %1").arg(parsed.error), 8000);
            return;
        }
        state->translated += SubtitleTranslate::stripBatchNumbers(batch.texts, parsed.texts);
        ++state->batchIndex;
        if (state->batchIndex < state->batches.size()) {
            (*sendNext)();
            return;
        }
        m_subtitleTranslateCancel = {};
        cleanupClient();
        if (m_project->currentSequence() != state->sequenceId) {
            if (m_backgroundJobs) m_backgroundJobs->removeJob(kJobId);
            statusBar()->showMessage(T("Untertitel übersetzen abgebrochen: andere Timeline geöffnet"), 6000);
            return;
        }
        const QString newName = SubtitleTranslate::translatedTrackName(state->oldName, state->language);
        const SubtitleTrack translated =
            SubtitleTranslate::apply(state->source, state->translated, newName, state->lineChars);
        if (translated.cues.isEmpty()) {
            if (m_backgroundJobs) m_backgroundJobs->removeJob(kJobId);
            statusBar()->showMessage(T("Untertitel übersetzen fehlgeschlagen: %1").arg(QStringLiteral("count mismatch")), 8000);
            return;
        }
        m_editor->addSubtitleTrack(translated, T("Untertitel übersetzen (%1)").arg(state->language));
        const QString doneText = T("%1 Untertitel übersetzt").arg(translated.cues.size());
        if (m_backgroundJobs) m_backgroundJobs->finishJob(kJobId, doneText);
        statusBar()->showMessage(doneText, 5000);
    });

    (*sendNext)();
}
