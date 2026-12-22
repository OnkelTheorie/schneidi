// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// The "AI" panel: chat with an AI that edits the open project (app/AiChat.h). Messages of the user and the AI, the
// AI's tool steps (one line each, opened with a click: arguments and answer; pictures as thumbnails), the input
// (Enter sends, Shift+Enter is a new line), Stop while it works (a red button, Escape anywhere in the panel), "New chat", "Copy" and the chat's tokens. Review
// mode: a bar "Accept / Discard" after a request that changed the project. Plan mode: a card per plan of the AI (its
// steps with reasons, a tick each, "Run" / "Discard"). Without a set-up provider: a short setup
// (provider, key, model) right here. MainWindow (MainWindowChat.cpp) decides what happens with a request (privacy
// notice, key, undo bookkeeping) and docks the panel left or right.

#include "app/AiChat.h"

#include <QWidget>

#include <functional>

class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QScrollArea;
class QStackedWidget;
class QTimer;
class QToolButton;
class QVBoxLayout;

class AiChatPanel : public QWidget {
    Q_OBJECT
public:
    enum class VoiceState { Idle, Recording, Transcribing };
    Q_ENUM(VoiceState)

    // Injectable voice input backends (real: VoiceoverRecorder + AiChatVoice, wired in MainWindowChat; tests: fakes)
    struct VoiceRecorder {
        std::function<void(const QString& wavPath, std::function<void()> onStarted,
                           std::function<void(float level)> onLevel,
                           std::function<void(const QString& error)> onFailed)>
            start;
        std::function<void(std::function<void(bool ok, const QString& error)> onStopped)> stop;
        std::function<void()> cancel;
    };

    struct VoiceTranscriber {
        std::function<bool(const QString& language, QString* missingMessage)> available;
        std::function<void(const QString& wavPath, const QString& language,
                           std::function<void(bool ok, const QString& text, const QString& error)> onFinished)>
            transcribe;
        std::function<void()> cancel;
    };

    explicit AiChatPanel(AiChat* chat, QWidget* parent = nullptr);
    ~AiChatPanel() override;

    // A request typed by the user: true = it went out (the input empties), false = it stays in the input
    void setSender(const std::function<bool(const QString& text)>& send) { m_send = send; }
    void sendText(const QString& text); // like typing it and pressing Enter (tests)
    QPlainTextEdit* input() const { return m_input; }
    QString workingText() const; // the working line (tests)
    // A local model silent this long gets the line why (it reads the whole request first); tests set less
    void setSlowHintMs(int ms) { m_slowHintMs = ms; }

    // Local voice input (mic button next to send): record -> transcribe -> insert at cursor (never sends automatically)
    void setVoiceRecorder(VoiceRecorder recorder) { m_voiceRecorder = std::move(recorder); }
    void setVoiceTranscriber(VoiceTranscriber transcriber) { m_voiceTranscriber = std::move(transcriber); }
    void setVoiceMaxMs(int ms) { m_voiceMaxMs = ms > 0 ? ms : 1; }
    void setVoiceOfferExtensions(bool on) { m_voiceOfferExtensions = on; }
    void toggleVoiceInput();
    void cancelVoiceInput();
    VoiceState voiceState() const { return m_voiceState; }
    bool voiceBusy() const { return m_voiceState != VoiceState::Idle; }
    QString voiceMessage() const;
    void clearVoiceMessage();
    QToolButton* voiceButton() const { return m_micButton; }

    // Setup page instead of the chat (no provider yet, or its key is missing). keyHint(provider): where the key
    // comes from when the user types none ("from ANTHROPIC_API_KEY"), empty = they have to give one
    struct SetupChoice {
        QString provider, key, model, address; // address: only for the own address ("custom")
    };
    void showSetup(bool on, const QString& provider = {}, const QString& message = {});
    bool setupShown() const;
    void setKeyHint(const std::function<QString(const QString& provider)>& hint) { m_keyHint = hint; }
    void setProviderText(const QString& text, const QString& tip); // the model; provider and address as tooltip
    void setDockedLeft(bool left);
    void setAdaptEnabled(bool on);
    // Phone sheet: no title of its own (the sheet has one), no docking, and the setup starts with what the AI does and
    // a button instead of an empty key field; without encrypted connections (an Android build without OpenSSL) it says
    // that the chat cannot work here yet
    void setCompact(bool on);
    static bool canConnect(); // TLS available (QSslSocket::supportsSsl); tests may pretend with SCHNEIDI_AI_NO_TLS=1

    // Review mode: the request changed the project, the user decides (the input waits meanwhile)
    void showApproval(const QString& text);
    void hideApproval();
    bool approvalShown() const;

signals:
    void setupDone(const SetupChoice& choice);
    void settingsRequested();
    void memoryRequested(); // the rules and notes for AIs (AiMemoryDialog)
    void adaptToggled(bool on); // "Adapt the AI to me" in the ⋯ menu
    void sideRequested(bool left);
    void hideRequested();
    void approved();
    void discarded();
    // Plan mode: the user runs the ticked steps of a plan card, or discards the plan
    void planRun(const QString& id, const QVector<int>& steps);
    void planDiscarded(const QString& id);
    // The "Rückgängig" of a change line (AiChat::addChange): the window takes the change back
    void changeUndoRequested(int token);
    // Voice input: whisper or a model is missing (opens ExtensionsDialog)
    void extensionsRequested();

protected:
    void resizeEvent(QResizeEvent* e) override;
    bool event(QEvent* e) override;             // Escape while the AI works: ours, not a window shortcut's
    void keyPressEvent(QKeyEvent* e) override; // Escape while the AI works: stop

private:
    void submit();
    void startVoiceInput();
    void stopVoiceInput();
    void showVoiceMessage(const QString& text, bool offerExtensions = false);
    void updateVoiceUi();
    void cleanupVoiceFile();
    void insertVoiceText(const QString& text);
    QString voiceLanguage() const;
    void elideProvider();
    void addEntry(int index);
    void updateEntry(int index);
    void rebuild();
    void flush(); // pending streamed text -> labels
    void updateBusy(bool busy);
    void updateUsage();
    void updateEmpty();
    void updateWorking(); // "the AI works …" while nothing else shows it
    void scrollDown(bool force);
    QWidget* buildSetup();
    void setupProviderChanged();

    AiChat* m_chat;
    std::function<bool(const QString&)> m_send;
    std::function<QString(const QString&)> m_keyHint;
    QStackedWidget* m_pages = nullptr;
    // Chat page
    QLabel* m_provider = nullptr;
    QString m_providerText;
    QToolButton* m_menuButton = nullptr;
    class QAction* m_left = nullptr;
    class QAction* m_right = nullptr;
    class QAction* m_adapt = nullptr;
    QScrollArea* m_scroll = nullptr;
    QWidget* m_list = nullptr;
    QVBoxLayout* m_listLayout = nullptr;
    QLabel* m_empty = nullptr;
    QLabel* m_working = nullptr;
    QVector<QWidget*> m_widgets; // one per chat entry
    QWidget* m_approval = nullptr;
    QLabel* m_approvalText = nullptr;
    QWidget* m_voiceNotice = nullptr;
    QLabel* m_voiceMessage = nullptr;
    QPushButton* m_voiceExtensions = nullptr;
    QPlainTextEdit* m_input = nullptr;
    QToolButton* m_micButton = nullptr;
    QToolButton* m_sendButton = nullptr;
    QLabel* m_usage = nullptr;
    QTimer* m_flush = nullptr;
    QTimer* m_tick = nullptr; // the working line's seconds while the model is silent
    QTimer* m_voiceLimit = nullptr; // max recording duration (60 s default)
    QTimer* m_voicePulse = nullptr; // pulsing dot / level ring animation while recording
    VoiceRecorder m_voiceRecorder;
    VoiceTranscriber m_voiceTranscriber;
    VoiceState m_voiceState = VoiceState::Idle;
    QString m_voiceWavPath;
    QString m_voiceLanguage;
    int m_voiceMaxMs = 60000;
    int m_voiceSerial = 0;
    int m_voicePulseStep = 0;
    float m_voiceLevel = 0.f;
    bool m_voiceOfferExtensions = true;
    QVector<int> m_dirty;
    bool m_follow = true; // the list sticks to the newest message
    int m_slowHintMs = 30000;
    // Setup page
    QComboBox* m_setupProvider = nullptr;
    QLineEdit* m_setupKey = nullptr;
    QLineEdit* m_setupAddress = nullptr;
    class QFormLayout* m_setupForm = nullptr;
    QWidget* m_setupIntro = nullptr; // setCompact: what the AI does + "KI einrichten"
    QWidget* m_setupBody = nullptr;  // the form, the start button and its message
    class QLabel* m_setupTitle = nullptr;
    class QLabel* m_headerTitle = nullptr;
    QWidget* m_header = nullptr;
    class QLabel* m_setupText = nullptr;
    void updateCompactHeader();
    class QPushButton* m_setupOpen = nullptr;
    bool m_compact = false;
    QLabel* m_setupKeyHint = nullptr;
    QComboBox* m_setupModel = nullptr;
    QLabel* m_setupMessage = nullptr;
};
