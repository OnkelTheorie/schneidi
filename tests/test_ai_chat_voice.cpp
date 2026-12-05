// SPDX-License-Identifier: AGPL-3.0-only
// AI chat voice input (app/AiChatPanel.h, app/AiChatVoice.h, app/VoiceoverRecorder.h, MainWindowActions):
// mic button beside send, click -> recording -> click -> transcribing -> inserted at cursor (existing text stays,
// field keeps focus, never sends automatically), Enter while recording stops instead of sending, Esc cancels
// recording and transcription, 60 s max limit (short limit injected), missing whisper model shows message +
// Extensions offer, missing input device / permission denied shows message and resets button, UI language hint
// (never auto-detect), temp WAV deleted, keybinding "KI-Chat: Spracheingabe" (unbound by default), and real
// VoiceoverRecorder clip capture with stand-in audio input.

#include "check.h"

#include "app/AiChat.h"
#include "app/AiChatPanel.h"
#include "app/AiChatVoice.h"
#include "app/InputBindings.h"
#include "app/MainWindow.h"
#include "app/VoiceoverRecorder.h"
#include "core/I18n.h"
#include "engine/Engine.h"

#include <QAction>
#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QTextCursor>
#include <QTimer>
#include <QToolButton>
#include <clocale>
#include <functional>

namespace {

bool waitFor(const std::function<bool()>& done, int ms = 5000)
{
    QElapsedTimer t;
    t.start();
    while (!done() && t.elapsed() < ms) QApplication::processEvents(QEventLoop::AllEvents, 10);
    return done();
}

struct FakeRecorder {
    QString lastWav;
    bool recording = false;
    bool failSync = false;
    bool failAsync = false;
    QString failMessage;
    bool stopFails = false;
    int startCalls = 0;
    int stopCalls = 0;
    int cancelCalls = 0;
    std::function<void(float)> levelCb;

    AiChatPanel::VoiceRecorder make()
    {
        AiChatPanel::VoiceRecorder r;
        r.start = [this](const QString& wavPath, std::function<void()> onStarted,
                         std::function<void(float)> onLevel, std::function<void(const QString&)> onFailed) {
            ++startCalls;
            lastWav = wavPath;
            if (failSync) {
                if (onFailed) onFailed(failMessage);
                return;
            }
            if (failAsync) {
                QTimer::singleShot(15, [msg = failMessage, onFailed = std::move(onFailed)] {
                    if (onFailed) onFailed(msg);
                });
                return;
            }
            // Write a tiny placeholder file so the test can verify temp WAV cleanup
            QFile f(wavPath);
            if (f.open(QIODevice::WriteOnly)) f.write("RIFFfake");
            recording = true;
            levelCb = std::move(onLevel);
            if (onStarted) onStarted();
        };
        r.stop = [this](std::function<void(bool, const QString&)> onStopped) {
            ++stopCalls;
            recording = false;
            levelCb = {};
            if (onStopped) onStopped(!stopFails, stopFails ? QStringLiteral("Nichts aufgenommen.") : QString());
        };
        r.cancel = [this] {
            ++cancelCalls;
            recording = false;
            levelCb = {};
        };
        return r;
    }
};

struct FakeTranscriber {
    bool isAvailable = true;
    QString missingMsg;
    QString lastWav;
    QString lastLang;
    int transcribeCalls = 0;
    int cancelCalls = 0;
    std::function<void(bool, const QString&, const QString&)> pendingFinish;

    AiChatPanel::VoiceTranscriber make()
    {
        AiChatPanel::VoiceTranscriber t;
        t.available = [this](const QString&, QString* msg) {
            if (!isAvailable && msg) *msg = missingMsg;
            return isAvailable;
        };
        t.transcribe = [this](const QString& wavPath, const QString& language,
                              std::function<void(bool, const QString&, const QString&)> onFinished) {
            ++transcribeCalls;
            lastWav = wavPath;
            lastLang = language;
            pendingFinish = std::move(onFinished);
        };
        t.cancel = [this] { ++cancelCalls; };
        return t;
    }

    void finish(bool ok, const QString& text, const QString& error = {})
    {
        auto cb = std::exchange(pendingFinish, {});
        if (cb) cb(ok, text, error);
    }
};

void testPanelFlow()
{
    AiChat chat;
    AiChatPanel panel(&chat);
    panel.resize(380, 500);
    panel.show();
    QApplication::processEvents();

    QStringList sent;
    panel.setSender([&sent](const QString& text) {
        sent << text;
        return true;
    });

    FakeRecorder rec;
    FakeTranscriber tr;
    panel.setVoiceRecorder(rec.make());
    panel.setVoiceTranscriber(tr.make());

    // ---- 1. Button presence, size, placement left of send ----
    auto* mic = panel.findChild<QToolButton*>("ai_voice");
    auto* send = panel.findChild<QToolButton*>("ai_send");
    if (!CHECK(mic && send)) return;
    CHECK(mic->isVisible());
    CHECK_EQ(mic->iconSize(), send->iconSize());
    CHECK_EQ(mic->focusPolicy(), Qt::NoFocus);
    CHECK(mic->geometry().right() <= send->geometry().left());
    CHECK_EQ(panel.voiceState(), AiChatPanel::VoiceState::Idle);
    CHECK_EQ(mic->toolTip(), T("Spracheingabe"));

    // ---- 2. Click -> recording -> click -> transcribing -> text inserted at cursor ----
    panel.input()->setPlainText("Hallo Welt");
    QTextCursor cur = panel.input()->textCursor();
    cur.setPosition(6); // "Hallo |Welt"
    panel.input()->setTextCursor(cur);
    panel.input()->setFocus();
    QApplication::processEvents();

    mic->click();
    CHECK_EQ(panel.voiceState(), AiChatPanel::VoiceState::Recording);
    CHECK_EQ(rec.startCalls, 1);
    CHECK(rec.recording);
    CHECK_EQ(mic->toolTip(), T("Aufnahme läuft – klicken zum Beenden"));
    CHECK(QFile::exists(rec.lastWav));
    // Portable temp path: inside QStandardPaths::TempLocation
    CHECK_EQ(QFileInfo(rec.lastWav).absoluteDir(), QDir(QStandardPaths::writableLocation(QStandardPaths::TempLocation)));
    if (rec.levelCb) rec.levelCb(0.75f); // level ring callback

    mic->click();
    CHECK_EQ(panel.voiceState(), AiChatPanel::VoiceState::Transcribing);
    CHECK_EQ(rec.stopCalls, 1);
    CHECK_EQ(tr.transcribeCalls, 1);
    CHECK_EQ(tr.lastLang, QString("de")); // explicit UI language hint, never "auto"
    CHECK_EQ(panel.input()->placeholderText(), T("Wird erkannt …"));
    CHECK(!mic->isEnabled());
    CHECK(sent.isEmpty());

    const QString wav1 = rec.lastWav;
    tr.finish(true, "schöne");
    CHECK_EQ(panel.voiceState(), AiChatPanel::VoiceState::Idle);
    CHECK_EQ(panel.input()->toPlainText(), QString("Hallo schöne Welt"));
    CHECK(panel.input()->placeholderText() != T("Wird erkannt …"));
    CHECK(mic->isEnabled());
    CHECK(panel.input()->hasFocus());
    CHECK(sent.isEmpty());          // never sends automatically
    CHECK(!QFile::exists(wav1));    // temp WAV deleted

    // ---- 3. Enter while recording stops instead of sending ----
    panel.input()->setPlainText("Clip teilen");
    cur = panel.input()->textCursor();
    cur.movePosition(QTextCursor::End);
    panel.input()->setTextCursor(cur);
    panel.input()->setFocus();

    mic->click();
    CHECK_EQ(panel.voiceState(), AiChatPanel::VoiceState::Recording);
    QTest::keyClick(panel.input(), Qt::Key_Return);
    CHECK(sent.isEmpty()); // did NOT send!
    CHECK_EQ(panel.voiceState(), AiChatPanel::VoiceState::Transcribing);
    tr.finish(true, "bei zwei Sekunden");
    CHECK_EQ(panel.voiceState(), AiChatPanel::VoiceState::Idle);
    CHECK_EQ(panel.input()->toPlainText(), QString("Clip teilen bei zwei Sekunden"));
    CHECK(sent.isEmpty());

    // Enter while Idle sends normally
    QTest::keyClick(panel.input(), Qt::Key_Return);
    CHECK_EQ(sent.size(), 1);
    CHECK_EQ(sent.first(), QString("Clip teilen bei zwei Sekunden"));
    CHECK(panel.input()->toPlainText().isEmpty());

    // ---- 4. Esc cancels recording (discard) ----
    panel.input()->setPlainText("Bleibt stehen");
    panel.input()->setFocus();
    const int prevTranscribe = tr.transcribeCalls;
    mic->click();
    CHECK_EQ(panel.voiceState(), AiChatPanel::VoiceState::Recording);
    const QString wavCancel = rec.lastWav;
    CHECK(QFile::exists(wavCancel));

    QTest::keyClick(panel.input(), Qt::Key_Escape);
    CHECK_EQ(panel.voiceState(), AiChatPanel::VoiceState::Idle);
    CHECK_EQ(rec.cancelCalls, 1);
    CHECK_EQ(tr.transcribeCalls, prevTranscribe); // never transcribed
    CHECK(!QFile::exists(wavCancel));             // temp WAV deleted
    CHECK_EQ(panel.input()->toPlainText(), QString("Bleibt stehen"));
    CHECK_EQ(mic->toolTip(), T("Spracheingabe"));

    // ---- 5. Esc cancels transcribing and drops stale completion ----
    mic->click();
    mic->click();
    CHECK_EQ(panel.voiceState(), AiChatPanel::VoiceState::Transcribing);
    const QString wavTransCancel = rec.lastWav;
    QTest::keyClick(panel.input(), Qt::Key_Escape);
    CHECK_EQ(panel.voiceState(), AiChatPanel::VoiceState::Idle);
    CHECK_EQ(tr.cancelCalls, 1);
    CHECK(!QFile::exists(wavTransCancel));
    CHECK(panel.input()->placeholderText() != T("Wird erkannt …"));
    // Stale async completion must be ignored
    tr.finish(true, "sollte nicht erscheinen");
    CHECK_EQ(panel.input()->toPlainText(), QString("Bleibt stehen"));

    // ---- 6. 60 s limit (injected short limit) stops automatically and transcribes ----
    panel.input()->clear();
    panel.setVoiceMaxMs(80);
    mic->click();
    CHECK_EQ(panel.voiceState(), AiChatPanel::VoiceState::Recording);
    CHECK(waitFor([&] { return panel.voiceState() == AiChatPanel::VoiceState::Transcribing; }, 2000));
    CHECK(!rec.recording);
    tr.finish(true, "Automatisch beendet");
    CHECK_EQ(panel.voiceState(), AiChatPanel::VoiceState::Idle);
    CHECK_EQ(panel.input()->toPlainText(), QString("Automatisch beendet"));
    CHECK_EQ(sent.size(), 1); // still not sent automatically
    panel.setVoiceMaxMs(60000);

    // ---- 7. No whisper model -> message + Extensions offer, recorder never started ----
    tr.isAvailable = false;
    tr.missingMsg.clear();
    const int startsBefore = rec.startCalls;
    int extRequested = 0;
    QObject::connect(&panel, &AiChatPanel::extensionsRequested, [&] { ++extRequested; });
    mic->click();
    CHECK_EQ(panel.voiceState(), AiChatPanel::VoiceState::Idle);
    CHECK_EQ(rec.startCalls, startsBefore);
    CHECK(panel.voiceMessage().contains("Whisper"));
    auto* extBtn = panel.findChild<QPushButton*>("ai_voice_extensions");
    if (CHECK(extBtn)) {
        CHECK(extBtn->isVisible());
        extBtn->click();
        CHECK_EQ(extRequested, 1);
    }

    // ---- 8. No input device / permission denied (sync and async) -> message, button back to normal ----
    tr.isAvailable = true;
    rec.failSync = true;
    rec.failMessage = "Kein Mikrofon angeschlossen.";
    mic->click();
    CHECK_EQ(panel.voiceState(), AiChatPanel::VoiceState::Idle);
    CHECK_EQ(panel.voiceMessage(), QString("Kein Mikrofon angeschlossen."));
    if (extBtn) CHECK(!extBtn->isVisible());
    CHECK(mic->isEnabled());
    CHECK_EQ(mic->toolTip(), T("Spracheingabe"));

    rec.failSync = false;
    rec.failAsync = true;
    rec.failMessage = "Mikrofonzugriff verweigert.";
    mic->click();
    CHECK_EQ(panel.voiceState(), AiChatPanel::VoiceState::Recording);
    CHECK(waitFor([&] { return panel.voiceState() == AiChatPanel::VoiceState::Idle; }, 2000));
    CHECK_EQ(panel.voiceMessage(), QString("Mikrofonzugriff verweigert."));
    CHECK(mic->isEnabled());
    CHECK_EQ(mic->toolTip(), T("Spracheingabe"));
    rec.failAsync = false;

    // ---- 9. Language hint follows UI language, never "auto" ----
    CHECK_EQ(AiChatVoice::normalizeLanguage("de"), QString("de"));
    CHECK_EQ(AiChatVoice::normalizeLanguage("en"), QString("en"));
    CHECK_EQ(AiChatVoice::normalizeLanguage("auto"), QString("de"));
    CHECK_EQ(AiChatVoice::normalizeLanguage(""), QString("de"));

    CHECK(I18n::switchTo("en"));
    mic->click();
    mic->click();
    CHECK_EQ(tr.lastLang, QString("en"));
    tr.finish(true, "Hello");
    CHECK(I18n::switchTo("de"));
}

void testMainWindowIntegration()
{
    qputenv("SCHNEIDI_AUDIO_INPUT", "sine:440");
    Engine engine;
    QString err;
    if (!CHECK(engine.init(&err))) return;
    std::setlocale(LC_NUMERIC, "C");
    MainWindow w(&engine);
    w.disableAutosave();
    w.resize(1280, 800);
    w.show();
    QApplication::processEvents();

    // Keybinding action registered, named "KI-Chat: Spracheingabe", unbound by default
    QAction* act = InputBindings::instance().action("ai_chat_voice");
    if (!CHECK(act)) return;
    CHECK_EQ(act->text(), T("KI-Chat: Spracheingabe"));
    CHECK_EQ(InputBindings::instance().defaultInputs("ai_chat_voice"), QStringList({"", ""}));

    // Real VoiceoverRecorder clip capture path (stand-in sine input): records WAV, deletes on cancel
    auto* rec = w.findChild<VoiceoverRecorder*>();
    if (!CHECK(rec)) return;
    QTemporaryDir tmp;
    const QString wav = tmp.filePath("clip.wav");
    bool started = false, stopped = false, stopOk = false;
    QString failErr, stopErr;
    float maxPeak = 0.f;
    rec->startClip(
        wav, [&] { started = true; }, [&](float level) { maxPeak = std::max(maxPeak, level); },
        [&](const QString& e) { failErr = e; });
    CHECK(waitFor([&] { return started || !failErr.isEmpty(); }, 3000));
    CHECK(started && failErr.isEmpty());
    CHECK(rec->clipRecording());
    CHECK(waitFor([&] { return maxPeak > 0.05f; }, 1000));
    rec->stopClip([&](bool ok, const QString& e) {
        stopOk = ok;
        stopErr = e;
        stopped = true;
    });
    CHECK(waitFor([&] { return stopped; }, 3000));
    CHECK(stopOk && stopErr.isEmpty());
    CHECK(!rec->clipRecording());
    CHECK(QFileInfo(wav).size() > 44);
    QFile::remove(wav);

    // Cancel removes the temp WAV
    const QString wavCancel = tmp.filePath("cancel.wav");
    started = false;
    rec->startClip(wavCancel, [&] { started = true; }, {}, {});
    CHECK(waitFor([&] { return started; }, 3000));
    rec->cancelClip();
    CHECK(!rec->clipRecording());
    CHECK(waitFor([&] { return !QFile::exists(wavCancel); }, 3000));
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("ai-chat-voice");
    I18n::install("de");

    testPanelFlow();
    testMainWindowIntegration();
    return Check::result();
}
