// SPDX-License-Identifier: AGPL-3.0-only
// AI chat voice input (app/AiChatPanel.h, app/AiChatVoice.h, app/VoiceoverRecorder.h, core/Transcript.h,
// MainWindowActions):
// - Panel flow with injected fake recorder + transcriber: mic button beside send, click -> recording -> click ->
//   transcribing -> inserted at cursor (existing text stays, focus kept, never auto-sends), Enter while recording
//   stops instead of sending, Esc cancels recording & transcription, 60 s limit (short limit injected), missing
//   whisper model -> message + Extensions offer, missing device / permission denied -> message & reset, UI language
//   hint (never "auto"), temp WAV deleted.
// - Model selection: user's stored transcribe/model first, else smallest multilingual installed model (never *.en
//   unless language is "en"), Transcript::text (punctuation, CJK/Thai), stale temp WAV startup sweep.
// - Real AiChatVoice with a stand-in whisper-cli: normal transcription, cancel during slow whisper, destroy during
//   slow whisper, and cancel followed immediately by destroy (WAV deleted, no callback fires).
// - Real VoiceoverRecorder regression in MainWindow: armed track meter paused during chat clip and restored after,
//   mutual refusal between voice-over take and chat clip, panel connected to real VoiceoverRecorder (real WAV handed
//   to transcriber, plus stop/Enter before a delayed input finishes opening).

#include "check.h"

#include "app/AiChat.h"
#include "app/AiChatPanel.h"
#include "app/AiChatVoice.h"
#include "app/InputBindings.h"
#include "app/MainWindow.h"
#include "app/VoiceoverRecorder.h"
#include "core/I18n.h"
#include "core/Transcript.h"
#include "engine/Engine.h"
#include "engine/Extensions.h"

#include <QAction>
#include <QApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QTextCursor>
#include <QTimer>
#include <QToolButton>
#include <QtEndian>
#include <chrono>
#include <clocale>
#include <cmath>
#include <cstring>
#include <functional>
#include <thread>

namespace {

// Stand-in whisper-cli (this binary copied to <tmp>/bin/whisper-cli): writes a marker if FAKE_WHISPER_STARTED is set,
// sleeps FAKE_WHISPER_SLEEP_MS ms if set, then writes a small JSON transcript.
int fakeWhisper(int argc, char** argv)
{
    QStringList args;
    for (int i = 1; i < argc; ++i) args << QString::fromLocal8Bit(argv[i]);
    if (const QString marker = qEnvironmentVariable("FAKE_WHISPER_STARTED"); !marker.isEmpty()) {
        QFile m(marker);
        if (m.open(QIODevice::WriteOnly)) {
            m.write("started");
            m.flush();
        }
    }
    if (const int sleepMs = qEnvironmentVariableIntValue("FAKE_WHISPER_SLEEP_MS"); sleepMs > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
    const int ofIdx = args.indexOf("-of");
    const QString out = ofIdx >= 0 && ofIdx + 1 < args.size() ? args[ofIdx + 1] : QStringLiteral("out");
    const int langIdx = args.indexOf("-l");
    const QString lang = langIdx >= 0 && langIdx + 1 < args.size() ? args[langIdx + 1] : QStringLiteral("de");
    const QJsonObject json{
        {"result", QJsonObject{{"language", lang}}},
        {"transcription",
         QJsonArray{
             QJsonObject{{"text", " Schneide"}, {"offsets", QJsonObject{{"from", 100}, {"to", 300}}}},
             QJsonObject{{"text", " bei"}, {"offsets", QJsonObject{{"from", 300}, {"to", 500}}}},
             QJsonObject{{"text", ","}, {"offsets", QJsonObject{{"from", 500}, {"to", 550}}}},
             QJsonObject{{"text", " zwei"}, {"offsets", QJsonObject{{"from", 550}, {"to", 750}}}},
             QJsonObject{{"text", " Sekunden"}, {"offsets", QJsonObject{{"from", 750}, {"to", 950}}}},
             QJsonObject{{"text", "."}, {"offsets", QJsonObject{{"from", 950}, {"to", 1000}}}},
         }}};
    QFile o(out + ".json");
    if (!o.open(QIODevice::WriteOnly)) return 4;
    o.write(QJsonDocument(json).toJson());
    return 0;
}

// Writes a tiny valid 16 kHz mono 16-bit PCM WAV with a 440 Hz tone (not silent, so whisper hallucinations filter keeps words)
bool writeToneWav(const QString& path, int ms = 600)
{
    constexpr int kRate = 16000;
    const int samples = kRate * ms / 1000;
    const quint32 dataBytes = quint32(samples * 2);
    QByteArray h(44, '\0');
    auto u32 = [&](int at, quint32 v) { qToLittleEndian<quint32>(v, h.data() + at); };
    auto u16 = [&](int at, quint16 v) { qToLittleEndian<quint16>(v, h.data() + at); };
    std::memcpy(h.data(), "RIFF", 4);
    u32(4, 36 + dataBytes);
    std::memcpy(h.data() + 8, "WAVEfmt ", 8);
    u32(16, 16);
    u16(20, 1);
    u16(22, 1);
    u32(24, kRate);
    u32(28, kRate * 2);
    u16(32, 2);
    u16(34, 16);
    std::memcpy(h.data() + 36, "data", 4);
    u32(40, dataBytes);
    QByteArray pcm(int(dataBytes), '\0');
    auto* s = reinterpret_cast<qint16*>(pcm.data());
    for (int i = 0; i < samples; ++i)
        s[i] = qint16(std::lround(12000.0 * std::sin(2.0 * 3.14159265358979323846 * 440.0 * i / kRate)));
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(h + pcm) == h.size() + pcm.size();
}

bool waitFor(const std::function<bool()>& done, int ms = 5000)
{
    QElapsedTimer t;
    t.start();
    while (!done() && t.elapsed() < ms) QApplication::processEvents(QEventLoop::AllEvents, 10);
    return done();
}

void settle(int ms = 100)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) QApplication::processEvents(QEventLoop::AllEvents, 10);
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
    CHECK_EQ(QFileInfo(rec.lastWav).absoluteDir(), QDir(QStandardPaths::writableLocation(QStandardPaths::TempLocation)));
    if (rec.levelCb) rec.levelCb(0.75f);

    mic->click();
    CHECK_EQ(panel.voiceState(), AiChatPanel::VoiceState::Transcribing);
    CHECK_EQ(rec.stopCalls, 1);
    CHECK_EQ(tr.transcribeCalls, 1);
    CHECK_EQ(tr.lastLang, QString("de"));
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
    CHECK(sent.isEmpty());
    CHECK(!QFile::exists(wav1));

    // ---- 3. Enter while recording stops instead of sending ----
    panel.input()->setPlainText("Clip teilen");
    cur = panel.input()->textCursor();
    cur.movePosition(QTextCursor::End);
    panel.input()->setTextCursor(cur);
    panel.input()->setFocus();

    mic->click();
    CHECK_EQ(panel.voiceState(), AiChatPanel::VoiceState::Recording);
    QTest::keyClick(panel.input(), Qt::Key_Return);
    CHECK(sent.isEmpty());
    CHECK_EQ(panel.voiceState(), AiChatPanel::VoiceState::Transcribing);
    tr.finish(true, "bei zwei Sekunden");
    CHECK_EQ(panel.voiceState(), AiChatPanel::VoiceState::Idle);
    CHECK_EQ(panel.input()->toPlainText(), QString("Clip teilen bei zwei Sekunden"));
    CHECK(sent.isEmpty());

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
    CHECK_EQ(tr.transcribeCalls, prevTranscribe);
    CHECK(!QFile::exists(wavCancel));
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
    CHECK_EQ(sent.size(), 1);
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
    CHECK_EQ(AiChatVoice::normalizeLanguage("AUTO"), QString("de"));
    CHECK_EQ(AiChatVoice::normalizeLanguage(""), QString("de"));

    CHECK(I18n::switchTo("en"));
    mic->click();
    mic->click();
    CHECK_EQ(tr.lastLang, QString("en"));
    tr.finish(true, "Hello");
    CHECK(I18n::switchTo("de"));
}

// Transcript::text (punctuation, CJK, Thai), model selection (user choice, smallest multilingual, *.en guard),
// stale temp WAV sweep, and real AiChatVoice with a stand-in whisper-cli (normal, cancel, destroy, cancel+destroy).
void testVoiceBackendAndSlowCancel()
{
    // ---- Transcript::text ----
    CHECK_EQ(Transcript::text({{0, 100, "Hallo"}, {100, 120, ","}, {120, 200, "Welt"}, {200, 220, "!"}}),
             QString("Hallo, Welt!"));
    CHECK_EQ(Transcript::text({{0, 100, "Er"}, {100, 200, "sagte"}, {200, 300, "\"Hallo\""}}),
             QString("Er sagte \"Hallo\""));
    CHECK_EQ(Transcript::text({{0, 100, "He"}, {100, 200, "said"}, {200, 300, QString::fromUtf8("“hello”")}}),
             QString::fromUtf8("He said “hello”"));
    CHECK_EQ(Transcript::text({{0, 100, QString::fromUtf8("你好")}, {100, 200, QString::fromUtf8("世界")}}),
             QString::fromUtf8("你好世界"));
    CHECK_EQ(Transcript::text({{0, 100, QString::fromUtf8("こんにちは")}, {100, 200, QString::fromUtf8("世界")}}),
             QString::fromUtf8("こんにちは世界"));
    CHECK_EQ(Transcript::text({{0, 100, QString::fromUtf8("สวัสดี")}, {100, 200, QString::fromUtf8("ครับ")}}),
             QString::fromUtf8("สวัสดีครับ"));

    // ---- isEnglishOnlyModel ----
    CHECK(AiChatVoice::isEnglishOnlyModel("/models/ggml-tiny.en.bin"));
    CHECK(AiChatVoice::isEnglishOnlyModel("/models/ggml-base.en-q5_1.bin"));
    CHECK(!AiChatVoice::isEnglishOnlyModel("/models/ggml-small-q5_1.bin"));
    CHECK(!AiChatVoice::isEnglishOnlyModel("/models/ggml-large-v3-turbo-q5_0.bin"));

    // ---- Stale temp WAV sweep ----
    {
        QTemporaryDir sweepDir;
        const QString oldWav = sweepDir.filePath("schneidi-chat-voice-old123.wav");
        const QString freshWav = sweepDir.filePath("schneidi-chat-voice-fresh123.wav");
        const QString otherFile = sweepDir.filePath("other-file.wav");
        const QDateTime twoHoursAgo = QDateTime::currentDateTimeUtc().addSecs(-7200);
        for (const QString& p : {oldWav, freshWav, otherFile}) {
            QFile f(p);
            CHECK(f.open(QIODevice::WriteOnly));
            f.write("data");
            f.close();
        }
        {
            QFile f(oldWav);
            CHECK(f.open(QIODevice::ReadWrite));
            CHECK(f.setFileTime(twoHoursAgo, QFileDevice::FileModificationTime));
        }
        {
            QFile f(otherFile);
            CHECK(f.open(QIODevice::ReadWrite));
            CHECK(f.setFileTime(twoHoursAgo, QFileDevice::FileModificationTime));
        }
        CHECK_EQ(AiChatVoice::sweepStaleTempFiles(3600, sweepDir.path()), 1);
        CHECK(!QFile::exists(oldWav));
        CHECK(QFile::exists(freshWav));
        CHECK(QFile::exists(otherFile));
    }

    // ---- Stand-in whisper-cli on PATH + fake models ----
    QTemporaryDir dir;
    QDir().mkpath(dir.filePath("bin"));
#ifdef Q_OS_WIN
    const QString fakeBin = dir.filePath("bin/whisper-cli.exe");
    const char pathSep = ';';
#else
    const QString fakeBin = dir.filePath("bin/whisper-cli");
    const char pathSep = ':';
#endif
    if (!CHECK(QFile::copy(QCoreApplication::applicationFilePath(), fakeBin))) return;
    QFile::setPermissions(fakeBin, QFile::permissions(fakeBin) | QFileDevice::ExeOwner | QFileDevice::ExeGroup
                                       | QFileDevice::ExeOther);
    const QByteArray oldPath = qgetenv("PATH");
    qputenv("PATH", dir.filePath("bin").toLocal8Bit() + pathSep + oldPath);

    auto makeModel = [&](const QString& name, int bytes) {
        const QString p = dir.filePath(name);
        QFile f(p);
        CHECK(f.open(QIODevice::WriteOnly));
        f.write(QByteArray(bytes, 'x'));
        return p;
    };
    const QString enTiny = makeModel("ggml-tiny.en.bin", 100);
    const QString multiSmall = makeModel("ggml-small.bin", 400);
    const QString multiTurbo = makeModel("ggml-large-v3-turbo.bin", 900);

    // Save/restore custom models & transcribe/model setting
    const QStringList oldCustom = Extensions::customWhisperModels();
    const QVariant oldChosen = QSettings().value("transcribe/model");

    // Only *.en installed: refused for "de", accepted for "en"
    Extensions::setCustomWhisperModels({enTiny});
    QSettings().remove("transcribe/model");
    CHECK(AiChatVoice::pickModel("de").isEmpty());
    CHECK_EQ(AiChatVoice::pickModel("en"), enTiny);

    // Multilingual + *.en: smallest multilingual for "de", *.en allowed for "en"
    Extensions::setCustomWhisperModels({multiTurbo, enTiny, multiSmall});
    CHECK_EQ(AiChatVoice::pickModel("de"), multiSmall);
    CHECK_EQ(AiChatVoice::pickModel("en"), enTiny);

    // User's stored transcribe/model wins when compatible; skipped when *.en for "de"
    QSettings().setValue("transcribe/model", multiTurbo);
    CHECK_EQ(AiChatVoice::pickModel("de"), multiTurbo);
    QSettings().setValue("transcribe/model", enTiny);
    CHECK_EQ(AiChatVoice::pickModel("de"), multiSmall);
    CHECK_EQ(AiChatVoice::pickModel("en"), enTiny);

    // ---- Real AiChatVoice with stand-in whisper-cli (requires ffmpeg for stage 0) ----
    if (Check::haveFfmpeg()) {
        QSettings().setValue("transcribe/model", multiSmall);

        // 1. Normal transcription: clean text from Transcript::text, WAV deleted
        {
            const QString wav = dir.filePath("normal.wav");
            CHECK(writeToneWav(wav));
            AiChatVoice voice;
            bool done = false, ok = false;
            QString text, err;
            voice.transcribe(wav, "de", [&](bool success, const QString& out, const QString& error) {
                ok = success;
                text = out;
                err = error;
                done = true;
            });
            CHECK(waitFor([&] { return done; }, 15000));
            if (!CHECK(ok)) std::printf("       transcribe failed: %s\n", qPrintable(err));
            CHECK_EQ(text, QString("Schneide bei, zwei Sekunden."));
            CHECK(!QFile::exists(wav));
        }

        // 2. Cancel during slow fake whisper: WAV deleted, no callback fires
        {
            const QString wav = dir.filePath("cancel-slow.wav");
            const QString marker = dir.filePath("started-cancel.flag");
            CHECK(writeToneWav(wav));
            qputenv("FAKE_WHISPER_SLEEP_MS", "5000");
            qputenv("FAKE_WHISPER_STARTED", marker.toUtf8());
            AiChatVoice voice;
            int callbacks = 0;
            voice.transcribe(wav, "de", [&](bool, const QString&, const QString&) { ++callbacks; });
            CHECK(waitFor([&] { return QFile::exists(marker); }, 10000));
            voice.cancel();
            CHECK(waitFor([&] { return !QFile::exists(wav); }, 5000));
            settle(150);
            CHECK_EQ(callbacks, 0);
        }

        // 3. Destroy during slow fake whisper: WAV deleted, no callback fires
        {
            const QString wav = dir.filePath("destroy-slow.wav");
            const QString marker = dir.filePath("started-destroy.flag");
            CHECK(writeToneWav(wav));
            qputenv("FAKE_WHISPER_STARTED", marker.toUtf8());
            int callbacks = 0;
            {
                AiChatVoice voice;
                voice.transcribe(wav, "de", [&](bool, const QString&, const QString&) { ++callbacks; });
                CHECK(waitFor([&] { return QFile::exists(marker); }, 10000));
            } // destructor kills whisper, waits for exit, deletes WAV
            CHECK(!QFile::exists(wav));
            settle(150);
            CHECK_EQ(callbacks, 0);
        }

        // 4. Cancel then immediately destroy before process exits: WAV still deleted, no callback
        {
            const QString wav = dir.filePath("cancel-destroy.wav");
            const QString marker = dir.filePath("started-cancel-destroy.flag");
            CHECK(writeToneWav(wav));
            qputenv("FAKE_WHISPER_STARTED", marker.toUtf8());
            int callbacks = 0;
            {
                AiChatVoice voice;
                voice.transcribe(wav, "de", [&](bool, const QString&, const QString&) { ++callbacks; });
                CHECK(waitFor([&] { return QFile::exists(marker); }, 10000));
                voice.cancel();
            }
            CHECK(!QFile::exists(wav));
            settle(150);
            CHECK_EQ(callbacks, 0);
        }

        qunsetenv("FAKE_WHISPER_SLEEP_MS");
        qunsetenv("FAKE_WHISPER_STARTED");
    }

    // Restore settings and PATH
    Extensions::setCustomWhisperModels(oldCustom);
    if (oldChosen.isValid()) QSettings().setValue("transcribe/model", oldChosen);
    else QSettings().remove("transcribe/model");
    qputenv("PATH", oldPath);
}

void testMainWindowAndVoiceoverRegression()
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

    // ---- Keybinding action registered, named "KI-Chat: Spracheingabe", unbound by default ----
    QAction* act = InputBindings::instance().action("ai_chat_voice");
    if (!CHECK(act)) return;
    CHECK_EQ(act->text(), T("KI-Chat: Spracheingabe"));
    CHECK_EQ(InputBindings::instance().defaultInputs("ai_chat_voice"), QStringList({"", ""}));

    auto* rec = w.findChild<VoiceoverRecorder*>();
    if (!CHECK(rec)) return;
    QTemporaryDir tmp;

    // ---- Review test #1: Voice-over regression with real recorder (armed meter + mutual refusal) ----
    rec->setArmedTrack(0);
    CHECK(waitFor([&] { return rec->metering(); }, 3000));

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
    CHECK(!rec->metering()); // meter paused while chat clip records
    CHECK(waitFor([&] { return maxPeak > 0.05f; }, 1000));

    // Mutual refusal: normal voice-over take refused while chat clip is recording
    QString takeErr;
    CHECK(!rec->start(&takeErr));
    CHECK(!takeErr.isEmpty());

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
    // Armed track meter comes back after chat clip ends
    CHECK(waitFor([&] { return rec->metering(); }, 3000));

    // Mutual refusal the other way round: chat clip refused while a voice-over take runs
    CHECK(rec->start(&takeErr));
    QString clipRefused;
    rec->startClip(
        tmp.filePath("refused.wav"), {}, {}, [&](const QString& e) { clipRefused = e; });
    CHECK(!clipRefused.isEmpty());
    CHECK(!rec->clipRecording());
    rec->cancel();
    rec->setArmedTrack(-1);

    // Cancel removes the temp WAV
    const QString wavCancel = tmp.filePath("cancel.wav");
    started = false;
    rec->startClip(wavCancel, [&] { started = true; }, {}, {});
    CHECK(waitFor([&] { return started; }, 3000));
    rec->cancelClip();
    CHECK(!rec->clipRecording());
    CHECK(waitFor([&] { return !QFile::exists(wavCancel); }, 3000));

    // ---- Review test #3: Panel connected to real VoiceoverRecorder in MainWindow + stop before open finishes ----
    w.showAiChat(true);
    AiChatPanel* panel = w.aiChatPanel();
    if (!CHECK(panel)) return;
    panel->showSetup(false);
    QApplication::processEvents();

    qint64 gotWavSize = 0;
    QString gotWavPath;
    AiChatPanel::VoiceTranscriber spy;
    spy.available = [](const QString&, QString*) { return true; };
    spy.transcribe = [&](const QString& path, const QString&,
                         std::function<void(bool, const QString&, const QString&)> onFinished) {
        gotWavPath = path;
        gotWavSize = QFileInfo(path).size();
        onFinished(true, QStringLiteral("Echte Aufnahme"), {});
    };
    spy.cancel = [] {};
    panel->setVoiceTranscriber(std::move(spy));

    // Normal real capture through panel -> real VoiceoverRecorder -> spy transcriber
    panel->input()->clear();
    panel->voiceButton()->click();
    CHECK_EQ(panel->voiceState(), AiChatPanel::VoiceState::Recording);
    settle(120);
    panel->voiceButton()->click();
    CHECK(waitFor([&] { return panel->voiceState() == AiChatPanel::VoiceState::Idle; }, 5000));
    CHECK(gotWavSize > 44);
    CHECK_EQ(panel->input()->toPlainText(), QString("Echte Aufnahme"));
    CHECK(panel->voiceMessage().isEmpty());
    CHECK(!QFile::exists(gotWavPath));

    // Stop / Enter BEFORE a slow-opening device finishes opening: clip is NOT lost!
    qputenv("SCHNEIDI_AUDIO_INPUT_DELAY", "150");
    gotWavSize = 0;
    gotWavPath.clear();
    panel->input()->clear();
    panel->voiceButton()->click();
    CHECK_EQ(panel->voiceState(), AiChatPanel::VoiceState::Recording);
    // Stop immediately (~0 ms, long before 150 ms open completes)
    QTest::keyClick(panel->input(), Qt::Key_Return);
    CHECK_EQ(panel->voiceState(), AiChatPanel::VoiceState::Transcribing);
    CHECK(waitFor([&] { return panel->voiceState() == AiChatPanel::VoiceState::Idle; }, 5000));
    CHECK(gotWavSize > 44);
    CHECK_EQ(panel->input()->toPlainText(), QString("Echte Aufnahme"));
    CHECK(panel->voiceMessage().isEmpty());
    CHECK(!QFile::exists(gotWavPath));
    qunsetenv("SCHNEIDI_AUDIO_INPUT_DELAY");
}

} // namespace

int main(int argc, char** argv)
{
    if (QFileInfo(QString::fromLocal8Bit(argv[0])).baseName() == QLatin1String("whisper-cli"))
        return fakeWhisper(argc, argv);

    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("ai-chat-voice");
    I18n::install("de");

    testPanelFlow();
    testVoiceBackendAndSlowCancel();
    testMainWindowAndVoiceoverRegression();
    return Check::result();
}
