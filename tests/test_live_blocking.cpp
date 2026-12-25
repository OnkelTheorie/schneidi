// SPDX-License-Identifier: AGPL-3.0-only
// An AI works live in the open project and the app stays usable: the real main window (offscreen, no sound device)
// with a project of 72 s (12 sound clips from WAV and MP3, some at speed 1.023), the real schneidi-cli sends its calls,
// and a timer in the event loop measures how long the UI thread does not come back (longest gap per call, printed).
// Ops that measure sound (mixer target_lufs, normalize, duck, sfx …) are rehearsed on a thread of their own first
// (Live::Server::rehearse): it took 25 s for target_lufs here. And what the user does meanwhile stays right: a changed
// fader, another timeline or project, a client that is gone.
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
#include <cmath>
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

// schneidi-cli runs while the app's event loop does; meanwhile = once, as soon as the app measures in the background
Answer cli(const QStringList& args, const std::function<void(QProcess&)>& meanwhile = {})
{
    idle(300); // what the call before left to do (waveforms, thumbnails)
    QProcess p;
    QEventLoop loop;
    QObject::connect(&p, &QProcess::finished, &loop, &QEventLoop::quit);
    QTimer::singleShot(180000, &loop, &QEventLoop::quit);
    p.start(Check::cliPath(), args);
    p.waitForStarted();
    QTimer watch;
    bool seen = false;
    if (meanwhile) {
        QObject::connect(&watch, &QTimer::timeout, &loop, [&] {
            if (seen || Cli::Live::backgroundJobs() == 0) return;
            seen = true;
            meanwhile(p);
        });
        watch.start(2);
    }
    Gap gap;
    QElapsedTimer t;
    t.start();
    loop.exec();
    const qint64 ms = t.elapsed();
    idle(100); // what the change sets off
    Answer a{QJsonDocument::fromJson(p.readAllStandardOutput()).object(), gap.worst(), ms};
    if (p.state() != QProcess::NotRunning) p.kill(), p.waitForFinished(2000);
    if (meanwhile) CHECK(seen);
    return a;
}

Answer edit(const QString& ops, const std::function<void(QProcess&)>& meanwhile = {})
{
    return cli({"edit", "@app", "--ops", ops}, meanwhile);
}

// The loudness an answer's note says it reached
double reached(const QJsonObject& answer)
{
    const QJsonArray notes = answer.contains("notes") ? answer["notes"].toArray() : answer["result"]["notes"].toArray();
    for (const QJsonValue& n : notes)
        if (n["loudness"].isObject()) return n["loudness"]["after_lufs"].toDouble();
    return 0;
}

constexpr int kLength = 1800; // 72 s at 25 fps

QString toneFile(const QString& path, int seconds, int freq, const QStringList& codec)
{
    // Bursts over a quiet floor: something to measure, for the limiter and for pauses
    return Check::makeMedia(path, QStringList{"-f", "lavfi", "-i",
                                              QString("aevalsrc='0.7*sin(2*PI*%1*t)*gt(sin(2*PI*t/3),0)+0.004*sin(2*PI*90*t)"
                                                      "|0.6*sin(2*PI*%1*t)*gt(sin(2*PI*t/3),0)':s=48000:d=%2")
                                                  .arg(freq).arg(seconds)} + codec);
}

// Two halves that run on their own (ctest: test_live_blocking and test_live_blocking_plans)
void test(const QString& dir, bool plans)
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

    // Applying an edit and answering reads takes a few frames; measuring here took seconds. (A busy computer keeps the
    // whole process waiting now and then, so the limit is far above what it takes and far below what measuring took)
    constexpr qint64 kLimit = 600;
    const auto row = [](const char* what, const Answer& a, bool ok = true) {
        std::printf("%-34s UI thread away %5lld ms, call %6lld ms %s\n", what, (long long)a.gap, (long long)a.ms,
                    a.json["ok"].toBool() ? "" : qPrintable(QString::fromUtf8(QJsonDocument(a.json).toJson(QJsonDocument::Compact)).left(300)));
        std::fflush(stdout);
        CHECK_EQ(a.json["ok"].toBool(), ok);
        CHECK(a.gap < kLimit);
        return a;
    };
    QUndoStack& stack = *p.undoStack();
    // One undo step per edit; taken back, the project is what it was
    const Timeline start = p.timeline();
    const auto step = [&](const char* what, const QString& ops) {
        const int before = stack.index();
        const Answer a = row(what, edit(ops));
        CHECK_EQ(stack.index(), before + 1);
        CHECK(!(p.timeline() == start));
        while (stack.index() > before) stack.undo();
        CHECK(p.timeline() == start);
        return a;
    };
    if (!plans) row("app state", cli({"app", "state"}));
    const QString volume = QString(R"({"op":"volume","clips":[%1],"db":-6},{"op":"fade","clips":[%1],"in":"0.5s","out":"0.5s"})").arg(takes[0]);
    const QString loud = R"({"op":"mixer","track":"master","target_lufs":-14})";
    if (!plans) {
        step("volume + fade", "[" + volume + "]");
        const Answer mixed = step("volume, fade, mixer target_lufs", "[" + volume + "," + loud + "]");
        CHECK(std::abs(reached(mixed.json) + 14) < 0.6);
        step("mixer target_lufs, one track", R"([{"op":"mixer","track":"A2","target_lufs":-20}])");
        step("normalize peak", QString(R"([{"op":"normalize","clips":[%1,%2],"mode":"peak"}])").arg(takes[0]).arg(takes[1]));
        step("normalize lufs", QString(R"([{"op":"normalize","clips":[%1,%2,%3],"mode":"lufs"}])").arg(takes[0]).arg(takes[1]).arg(song[0]));
        step("duck", QString(R"([{"op":"duck","clips":[%1,%2],"under":"A2"}])").arg(song[0]).arg(song[1]));
        step("sfx", R"([{"op":"sfx","on":"cuts","kind":"whoosh"}])");
        step("cut_pauses after another op", "[" + volume + R"(,{"op":"cut_pauses","tracks":"A2"}])");
    }

    // The same result as on the file, where nothing is rehearsed
    const auto onFile = [&](const QString& ops) {
        const QString copy = dir + "/copy.schneidi";
        QFile::remove(copy);
        CHECK(ProjectFile::save(p.data(), copy, &err));
        const Answer a = cli({"edit", copy, "--ops", ops});
        ProjectData d;
        CHECK(a.json["ok"].toBool() && ProjectFile::load(copy, &d, &err));
        Project other;
        other.load(d);
        return other.timeline().masterVolumeDb;
    };
    const QString both = "[" + volume + "," + loud + "]";
    const double alone = onFile(both);
    const int before = stack.index();
    if (!plans) {
        // The user pulls a fader while the AI's edit measures: measured again with it, both changes there
        const auto fader = [&] { p.edit("fader", [](Timeline& tl) { tl.audio[0].volumeDb = -9; }); };
        row("a fader moved meanwhile", edit(both, [&](QProcess&) { fader(); }));
        CHECK_EQ(p.timeline().audio[0].volumeDb, -9.0);
        CHECK_EQ(stack.index(), before + 2);
        const double withFader = p.timeline().masterVolumeDb;
        stack.undo();
        CHECK(std::abs(withFader - onFile(both)) < 0.001);
        CHECK(std::abs(withFader - alone) > 0.5);
        stack.undo();
        CHECK(p.timeline() == start);

        // Another timeline opened meanwhile: the edit lands on the one it was meant for, the new one stays open
        const int film = p.currentSequence();
        int other = 0;
        row("another timeline opened meanwhile", edit(both, [&](QProcess&) {
            p.editSequences("new", [&](QVector<Sequence>& all, int& current) {
                Sequence q;
                q.id = other = p.newClipId() + 1000;
                q.name = "Other";
                all << q;
                current = q.id;
            });
        }));
        CHECK_EQ(p.currentSequence(), other);
        CHECK_EQ(p.timeline().masterVolumeDb, 0.0);
        CHECK(std::abs(p.sequence(film)->timeline.masterVolumeDb - alone) < 0.001);
        while (stack.index() > before) stack.undo();
        CHECK_EQ(p.currentSequence(), film);
        CHECK(p.timeline() == start);

        // The client is gone: nothing changes, and the next one is served
        edit(both, [](QProcess& client) { client.kill(); });
        idle(500);
        CHECK_EQ(Cli::Live::backgroundJobs(), 0);
        CHECK_EQ(stack.index(), before);
        CHECK(p.timeline() == start);

        // The playhead moved meanwhile: a recording without a place still goes where it was when the call came in
        const int at = w.livePlayhead();
        row("the playhead moved meanwhile", edit("[" + loud + QString(R"(,{"op":"voiceover","file":"%1","track":"new"}])").arg(wav),
                                                 [&](QProcess&) { engine.seek(900); }));
        CHECK(w.livePlayhead() != at);
        if (CHECK(p.timeline().audio.size() > 2 && !p.timeline().audio[2].clips.isEmpty()))
            CHECK_EQ(p.timeline().audio[2].clips[0].start, at);
        while (stack.index() > before) stack.undo();
        // ... and one with its place in 'params' goes there
        row("the same with a place", edit("[" + loud + QString(R"(,{"op":"voiceover","file":"%1","track":"new","params":{"at":300}}])").arg(wav),
                                          [&](QProcess&) { engine.seek(600); }));
        if (CHECK(p.timeline().audio.size() > 2 && !p.timeline().audio[2].clips.isEmpty()))
            CHECK_EQ(p.timeline().audio[2].clips[0].start, 300);
        while (stack.index() > before) stack.undo();
        CHECK(p.timeline() == start);
        return;
    }

    // A plan measures when it is made; running it (the chat's plan card, on the UI thread) does not measure again
    const Answer plan = row("plan", cli({"edit", "@app", "--plan", "--ops", both}));
    const QString id = plan.json["plan"]["id"].toString(plan.json["result"]["plan"]["id"].toString());
    CHECK(!id.isEmpty());
    CHECK(p.timeline() == start);
    QElapsedTimer t;
    t.start();
    const QJsonObject ran = server.runForChat("edit", {{"project", "@app"}, {"plan_id", id}, {"run", "all"}});
    std::printf("%-34s %lld ms\n", "run the plan", (long long)t.elapsed());
    CHECK(t.elapsed() < kLimit);
    CHECK(ran["ok"].toBool());
    CHECK(std::abs(p.timeline().masterVolumeDb - alone) < 0.001);
    stack.undo();

    // Only some steps of a plan: the mix sounds different without the others, so it is measured anew - not on the UI
    // thread, not with the numbers of the whole plan and without making the plan stale (a split gives out clip ids)
    const QString some = QString(R"([{"op":"split","at":450},%1,%2])").arg(volume, loud);
    const QString without = QString(R"([{"op":"split","at":450},%1])").arg(loud);
    const double partly = onFile(without);
    CHECK(std::abs(partly - onFile(some)) > 0.0005);
    const auto planned = [&](const char* what) {
        const Answer a = row(what, cli({"edit", "@app", "--plan", "--ops", some}));
        return a.json["plan"]["id"].toString(a.json["result"]["plan"]["id"].toString());
    };
    const QString first = planned("plan of four steps");
    const Answer steps = row("some of its steps", cli({"edit", "@app", "--plan_id", first, "--run", "[1,4]"}));
    CHECK_EQ(stack.index(), before + 1);
    CHECK(std::abs(p.timeline().masterVolumeDb - partly) < 0.001);
    stack.undo();
    CHECK(p.timeline() == start);
    // The same from the chat's plan card
    const QString second = planned("plan for the card");
    const QJsonObject chosen{{"project", "@app"}, {"plan_id", second}, {"run", QJsonArray{1, 4}}};
    {
        idle(300);
        Gap gap;
        bool ready = false;
        QEventLoop loop;
        QTimer::singleShot(60000, &loop, &QEventLoop::quit);
        server.preparePlan(chosen, [&] { ready = true, loop.quit(); });
        CHECK(!ready);
        loop.exec();
        CHECK(ready);
        const QJsonObject done = server.runForChat("edit", chosen);
        std::printf("%-34s UI thread away %5lld ms\n", "some steps from the card", (long long)gap.worst());
        CHECK(gap.worst() < kLimit);
        CHECK(done["ok"].toBool());
        CHECK_EQ(stack.index(), before + 1);
        CHECK(std::abs(p.timeline().masterVolumeDb - partly) < 0.001);
        stack.undo();
    }

    // An edit that fails leaves the ids as they were, too (part of the saved project: a plan made before still runs)
    const auto ids = p.lastIds();
    row("an edit that fails", edit(R"([{"op":"split","at":450},{"op":"duplicate_timeline"},{"op":"split","at":-5,"clip":99999}])"), false);
    CHECK_EQ(p.lastIds().sequence, ids.sequence);
    CHECK_EQ(p.lastIds().clip, ids.clip);
    CHECK_EQ(p.lastIds().link, ids.link);
    CHECK(p.timeline() == start);

    // The track of the voice gets its name while the pauses are measured: they are those of the voice, not of both
    const Answer pauses = row("a voice track named meanwhile", edit("[" + volume + R"(,{"op":"cut_pauses"}])", [&](QProcess&) {
        p.edit("name", [](Timeline& tl) { tl.audio[0].name = "Voice"; });
    }));
    const QByteArray heard = QJsonDocument(pauses.json).toJson(QJsonDocument::Compact);
    CHECK(heard.contains(R"("threshold_db")"));
    CHECK(heard.contains(R"("tracks":[{"threshold_db":)"));
    CHECK(heard.contains(R"("track":"A1"}])")); // the only one
    while (stack.index() > before) stack.undo();
    CHECK(p.timeline() == start);

    // The file written anew between the plan and its run: the new sound counts
    const Answer old = row("plan before the file changes", cli({"edit", "@app", "--plan", "--ops",
        QString(R"([{"op":"normalize","clips":[%1],"mode":"peak"}])").arg(takes[0])}));
    const QString third = old.json["plan"]["id"].toString(old.json["result"]["plan"]["id"].toString());
    // (and one whose pauses were measured by schneidi-cli: they are of the old file)
    const Answer cuts = row("plan of pauses", cli({"edit", "@app", "--plan", "--ops", R"([{"op":"cut_pauses","tracks":"A2"}])"}));
    const QString fourth = cuts.json["plan"]["id"].toString(cuts.json["result"]["plan"]["id"].toString());
    // (and a loudness plan for the chat's card)
    const QString fifth = planned("another plan for the card");
    const QString quiet = Check::makeMedia(dir + "/quiet.wav", {"-i", wav, "-af", "volume=-12dB", "-c:a", "pcm_s16le"});
    CHECK(!quiet.isEmpty() && QFile::remove(wav) && QFile::rename(quiet, wav));
    row("its run", cli({"edit", "@app", "--plan_id", third, "--run", "all"}));
    const double gain = p.timeline().audio[1].clips[0].volumeDb;
    std::printf("normalized by %.2f dB\n", gain);
    CHECK(gain > 8); // the old file needed about 3 dB (the fader ends at 12)
    stack.undo();

    CHECK_EQ(row("the pauses of the old file", cli({"edit", "@app", "--plan_id", fourth, "--run", "all"}), false).code(),
             QString("PAUSES_STALE"));
    CHECK(p.timeline() == start);
    {
        const QJsonObject all{{"project", "@app"}, {"plan_id", fifth}, {"run", "all"}};
        // Not measured on the UI thread, whoever forgot to prepare it
        Gap gap;
        bool ready = false;
        QEventLoop loop;
        QTimer::singleShot(60000, &loop, &QEventLoop::quit);
        QJsonObject done;
        server.preparePlan(all, [&] { ready = true, done = server.runForChat("edit", all), loop.quit(); });
        CHECK(!ready);
        loop.exec();
        std::printf("%-34s UI thread away %5lld ms\n", "all steps, the file changed", (long long)gap.worst());
        CHECK(ready && done["ok"].toBool());
        CHECK(gap.worst() < kLimit);
        stack.undo();
    }

    // Another project opened meanwhile: refused, nothing of it touched
    ProjectData empty;
    empty.format = p.format();
    const Answer late = row("another project meanwhile", edit(both, [&](QProcess&) { p.load(empty); }), false);
    CHECK_EQ(late.code(), QString("PROJECT_CHANGED"));
    CHECK_EQ(p.undoStack()->count(), 0);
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
    test(dir.path(), app.arguments().contains("plans"));
    return Check::result();
}
