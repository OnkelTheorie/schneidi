// SPDX-License-Identifier: AGPL-3.0-only
// An AI works live in the open project and the app stays usable: the real main window (offscreen, no sound device)
// with a video-sized project (144 s, 12 sound clips from WAV and MP3, some at speed 1.023), the real schneidi-cli
// sends its calls, and a timer in the event loop measures how long the UI thread does not come back (longest gap per
// call, printed). Ops that measure sound (mixer target_lufs, normalize, duck, sfx …) are measured by schneidi-cli.
#include "check.h"

#include "app/MainWindow.h"
#include "app/Theme.h"
#include "cli/Live.h"
#include "core/AppPaths.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/TimelineOps.h"
#include "engine/Engine.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QTimer>
#include <QUndoStack>

#include <algorithm>
#include <clocale>
#include <functional>

namespace {

// Longest time between two rounds of the event loop
class Gap : public QObject {
public:
    Gap()
    {
        m_timer.setTimerType(Qt::PreciseTimer);
        connect(&m_timer, &QTimer::timeout, this, [this] { m_worst = std::max(m_worst, m_clock.restart()); });
        m_timer.start(1);
        m_clock.start();
    }
    void reset() { m_worst = 0, m_clock.restart(); }
    qint64 worst() const { return std::max(m_worst, m_clock.elapsed()); }

private:
    QTimer m_timer;
    QElapsedTimer m_clock;
    qint64 m_worst = 0;
};

struct Answer {
    QJsonObject json;
    qint64 gap = 0, ms = 0;
    QString code() const { return json["error"]["code"].toString(); }
};

void idle(int ms)
{
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}

// schneidi-cli runs while the app's event loop does; meanwhile = once, `afterMs` after its start
Answer cli(const QStringList& args, const std::function<void()>& meanwhile = {}, int afterMs = 0)
{
    idle(300); // what the call before left to do (waveforms, thumbnails)
    QProcess p;
    QEventLoop loop;
    QObject::connect(&p, &QProcess::finished, &loop, &QEventLoop::quit);
    QTimer::singleShot(180000, &loop, &QEventLoop::quit);
    p.start(Check::cliPath(), args);
    p.waitForStarted();
    if (meanwhile) QTimer::singleShot(afterMs, &loop, meanwhile);
    Gap gap;
    QElapsedTimer t;
    t.start();
    loop.exec();
    const qint64 ms = t.elapsed();
    idle(100); // what the change sets off
    Answer a{QJsonDocument::fromJson(p.readAllStandardOutput()).object(), gap.worst(), ms};
    if (p.state() != QProcess::NotRunning) p.kill(), p.waitForFinished(2000);
    return a;
}

Answer edit(const QString& ops, const std::function<void()>& meanwhile = {}, int afterMs = 0)
{
    return cli({"edit", "@app", "--ops", ops}, meanwhile, afterMs);
}

constexpr int kLength = 3600; // 144 s at 25 fps

QString toneFile(const QString& path, int seconds, int freq, const QStringList& codec)
{
    // Bursts over a quiet floor: something to measure, for the limiter and for pauses
    return Check::makeMedia(path, QStringList{"-f", "lavfi", "-i",
                                              QString("aevalsrc='0.7*sin(2*PI*%1*t)*gt(sin(2*PI*t/3),0)+0.004*sin(2*PI*90*t)"
                                                      "|0.6*sin(2*PI*%1*t)*gt(sin(2*PI*t/3),0)':s=48000:d=%2")
                                                  .arg(freq).arg(seconds)} + codec);
}

void test(const QString& dir)
{
    const QString wav = toneFile(dir + "/voice.wav", 40, 300, {"-c:a", "pcm_s16le"});
    const QString mp3 = toneFile(dir + "/music.mp3", 160, 220, {"-c:a", "libmp3lame", "-b:a", "192k"});
    const QString shot = Check::makeMedia(dir + "/shot.mp4", {"-f", "lavfi", "-i", "testsrc2=size=640x360:rate=25:duration=30",
                                                              "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p"});
    if (!CHECK(!wav.isEmpty() && !mp3.isEmpty() && !shot.isEmpty())) return;
    Engine engine;
    QString err;
    if (!CHECK(engine.init(&err))) return;
    std::setlocale(LC_NUMERIC, "C");
    MainWindow w(&engine);
    w.disableAutosave();
    w.resize(1600, 950);
    w.show();
    Project& p = *w.liveProject();
    for (const QString& f : {wav, mp3, shot}) p.addMedia(Engine::probe(p.format(), f));
    // V1: five shots; A1: two halves of the song, faster; A2: ten takes, some faster
    p.edit("setup", [&](Timeline& tl) {
        while (tl.audio.size() < 2) tl.audio << Track{TrackKind::Audio};
        const auto put = [&](Track& t, const QString& file, int start, int length, int in, double speed) {
            Clip c;
            c.id = p.newClipId();
            c.mediaPath = file;
            c.start = start;
            c.in = in;
            c.out = in + length - 1;
            c.speed = speed;
            t.clips << c;
        };
        for (int i = 0; i < 5; ++i) put(tl.video[0], shot, i * kLength / 5, kLength / 5, 0, 1);
        put(tl.audio[0], mp3, 0, kLength / 2, 0, 1.023);
        put(tl.audio[0], mp3, kLength / 2, kLength / 2, kLength / 2, 1.023);
        for (int i = 0; i < 10; ++i) put(tl.audio[1], wav, i * kLength / 10, kLength / 10 - 40, i * 30, i % 2 ? 1.023 : 1);
        tl.masterLimiter = true;
    });
    CHECK_EQ(TimelineOps::endFrame(p.timeline()), kLength);
    QVector<int> song, takes;
    for (const Clip& c : p.timeline().audio[0].clips) song << c.id;
    for (const Clip& c : p.timeline().audio[1].clips) takes << c.id;
    CHECK(w.liveSave(dir + "/film.schneidi", &err));
    Cli::Live::Server server(&w);
    if (!CHECK(server.start(&err))) return;
    idle(3000); // waveforms, thumbnails

    const auto row = [](const char* what, const Answer& a) {
        std::printf("%-34s UI thread away %5lld ms, call %6lld ms %s\n", what, (long long)a.gap, (long long)a.ms,
                    a.json["ok"].toBool() ? "" : qPrintable(QString::fromUtf8(QJsonDocument(a.json).toJson(QJsonDocument::Compact)).left(300)));
        std::fflush(stdout);
        return a;
    };
    const auto undo = [&](int steps = 1) {
        while (steps-- > 0) p.undoStack()->undo();
    };
    row("idle", [] { Gap g; idle(500); return Answer{{{"ok", true}}, g.worst(), 500}; }());
    row("app state", cli({"app", "state"}));
    row("info", cli({"info", "@app"}));
    const QString volume = QString(R"({"op":"volume","clips":[%1],"db":-6},{"op":"fade","clips":[%1],"in":"0.5s","out":"0.5s"})").arg(takes[0]);
    row("volume + fade", edit("[" + volume + "]")), undo();
    const QString loud = R"({"op":"mixer","track":"master","target_lufs":-14})";
    row("volume, fade, mixer target_lufs", edit("[" + volume + "," + loud + "]")), undo();
    row("mixer target_lufs, one track", edit(R"([{"op":"mixer","track":"A2","target_lufs":-20}])")), undo();
    row("normalize peak", edit(QString(R"([{"op":"normalize","clips":[%1,%2],"mode":"peak"}])").arg(takes[0]).arg(takes[1]))), undo();
    row("normalize lufs", edit(QString(R"([{"op":"normalize","clips":[%1,%2,%3],"mode":"lufs"}])").arg(takes[0]).arg(takes[1]).arg(song[0]))), undo();
    row("duck", edit(QString(R"([{"op":"duck","clips":[%1,%2],"under":"A2"}])").arg(song[0]).arg(song[1]))), undo();
    row("sfx", edit(R"([{"op":"sfx","sound":"whoosh","on":"cuts"}])")), undo();
    row("music_bed", edit(R"([{"op":"music_bed","mood":"calm","from":0,"to":"60s"}])")), undo();
    row("cut_pauses after another op", edit("[" + volume + R"(,{"op":"cut_pauses","tracks":"A2"}])"));
    undo();
    row("render to mp3", cli({"render", "@app", "--out", dir + "/out.mp3", "--overwrite"}));
    row("frames", cli({"frames", "@app", "--count", "4", "--out", dir + "/frames"}));
    row("app save", cli({"app", "save"}));
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    AppPaths::setProgramNames(); // the folders of the program itself (isolated by initEnv): schneidi-cli looks for the app there
    Theme::apply(app);
    I18n::install("de");
    if (!Check::haveFfmpeg()) return Check::kSkip;
    QTemporaryDir dir;
    test(dir.path());
    return Check::result();
}
