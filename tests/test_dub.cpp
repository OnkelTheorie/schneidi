// SPDX-License-Identifier: AGPL-3.0-only
// Subtitle dubbing with Piper ("Nachsprechen", 0.27): pure timing decisions (core/Dub), one-undo-step placement +
// ducking (Editor::addDubTrack), and CLI op `dub` + prepareSpeech using fake_piper.h (no network, no real piper).
#include "check.h"
#include "fake_piper.h"

#include "cli/Commands.h"
#include "cli/CommandsDetail.h"
#include "core/Dub.h"
#include "core/Ducking.h"
#include "core/Editor.h"
#include "core/Keyframes.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/Selection.h"
#include "core/Speech.h"
#include "engine/Extensions.h"
#include "engine/Tts.h"

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QUndoStack>

#include <clocale>
#include <cmath>
#include <iostream>

namespace {

int fakeRuns(const QString& log)
{
    QFile f(log);
    if (!f.open(QIODevice::ReadOnly)) return 0;
    return int(f.readAll().count("--model"));
}

QByteArray readLog(const QString& log)
{
    QFile f(log);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

void testPlanCore()
{
    std::printf("dub plan core\n");
    // Empty input
    {
        const Dub::Plan p = Dub::plan({}, 25.0);
        CHECK(p.lines.isEmpty());
        CHECK_EQ(p.spedUpCount, 0);
        CHECK_EQ(p.tooLongCount, 0);
        CHECK(p.tooLongCues.isEmpty());
    }

    // 4 cues at 25 fps:
    // 1) [0, 50), next at 100 -> room = 100. natural = 40 -> fits inside cue, speed 1.0, runsIntoPause = false
    // 2) [100, 140), next at 200 -> room = 100. natural = 75 -> fits in room, runs into pause, speed 1.0
    // 3) [200, 260), next at 300 -> room = 100. natural = 115 -> a bit long -> speed 1.15 (in 1..1.25), fits, runsIntoPause = true
    // 4) [300, 350), next at 400 -> room = 100. natural = 160 -> far too long -> speed 1.25, tooLong = true, counted
    // 5) [400, 450) (last cue) -> room = 50 + 25 (1 s) = 75. natural = 70 -> fits in last-cue room, speed 1.0, runsIntoPause = true
    const QVector<Dub::LineInput> inputs{
        {1, 0, 50, 40},
        {2, 100, 140, 75},
        {3, 200, 260, 115},
        {4, 300, 350, 160},
        {5, 400, 450, 70},
    };
    const Dub::Plan p = Dub::plan(inputs, 25.0, Dub::kDefaultMaxSpeed);
    if (!CHECK_EQ(int(p.lines.size()), 5)) return;

    // Cue 1: fits inside cue
    CHECK_EQ(p.lines[0].room, 100);
    CHECK(std::abs(p.lines[0].speed - 1.0) < 1e-6);
    CHECK(!p.lines[0].spedUp);
    CHECK(!p.lines[0].tooLong);
    CHECK(!p.lines[0].runsIntoPause);

    // Cue 2: fits in room by running into following pause
    CHECK_EQ(p.lines[1].room, 100);
    CHECK(std::abs(p.lines[1].speed - 1.0) < 1e-6);
    CHECK(!p.lines[1].spedUp);
    CHECK(!p.lines[1].tooLong);
    CHECK(p.lines[1].runsIntoPause);

    // Cue 3: a bit long -> sped up between 1.0 and 1.25 so it fits
    CHECK_EQ(p.lines[2].room, 100);
    CHECK(p.lines[2].speed > 1.0 && p.lines[2].speed <= 1.25);
    CHECK(double(p.lines[2].naturalFrames) / p.lines[2].speed <= double(p.lines[2].room) + 1e-6);
    CHECK(p.lines[2].spedUp);
    CHECK(!p.lines[2].tooLong);
    CHECK(p.lines[2].runsIntoPause);

    // Cue 4: far too long -> capped at 1.25, counted as too long, does not move cue 5
    CHECK_EQ(p.lines[3].room, 100);
    CHECK(std::abs(p.lines[3].speed - 1.25) < 1e-6);
    CHECK(p.lines[3].spedUp);
    CHECK(p.lines[3].tooLong);
    CHECK(p.lines[3].runsIntoPause);
    CHECK_EQ(p.lines[4].start, 400);

    // Cue 5: last cue room = cue length (50) + 1 s (25) = 75
    CHECK_EQ(p.lines[4].room, 75);
    CHECK(std::abs(p.lines[4].speed - 1.0) < 1e-6);
    CHECK(!p.lines[4].spedUp);
    CHECK(!p.lines[4].tooLong);
    CHECK(p.lines[4].runsIntoPause);

    // Summary counts & note
    CHECK_EQ(p.spedUpCount, 2);
    CHECK_EQ(p.tooLongCount, 1);
    CHECK_EQ(p.tooLongCues, QVector<int>{4});
    CHECK_EQ(Dub::summaryNote(p), QString("5 lines, 2 sped up, 1 too long (cue numbers 4)"));

    // Last cue that slightly exceeds (cue end + 1 s) -> sped up; far exceeds -> 1.25 and counted
    {
        const Dub::Plan lastSpd = Dub::plan({{1, 100, 150, 85}}, 25.0, 1.25); // room = 75, 85/75 = 1.133 -> 1.14
        CHECK_EQ(lastSpd.lines[0].room, 75);
        CHECK(lastSpd.lines[0].speed > 1.0 && lastSpd.lines[0].speed <= 1.25);
        CHECK(lastSpd.lines[0].spedUp);
        CHECK(!lastSpd.lines[0].tooLong);
        CHECK_EQ(Dub::summaryNote(lastSpd), QString("1 lines, 1 sped up, 0 too long"));

        const Dub::Plan lastTooLong = Dub::plan({{7, 100, 150, 120}}, 25.0, 1.25); // room = 75, 120/75 = 1.6 > 1.25
        CHECK(std::abs(lastTooLong.lines[0].speed - 1.25) < 1e-6);
        CHECK(lastTooLong.lines[0].tooLong);
        CHECK_EQ(lastTooLong.tooLongCues, QVector<int>{7});
    }

    // Custom max_speed: 1.0 (never speeds up) and 1.5 (fits 1.4x)
    {
        const Dub::Plan noSpeedup = Dub::plan({{1, 0, 50, 110}, {2, 100, 150, 40}}, 25.0, 1.0);
        CHECK(std::abs(noSpeedup.lines[0].speed - 1.0) < 1e-6);
        CHECK(!noSpeedup.lines[0].spedUp);
        CHECK(noSpeedup.lines[0].tooLong);
        CHECK_EQ(noSpeedup.spedUpCount, 0);
        CHECK_EQ(noSpeedup.tooLongCount, 1);

        const Dub::Plan higherCap = Dub::plan({{1, 0, 50, 140}, {2, 100, 150, 40}}, 25.0, 1.5);
        CHECK(std::abs(higherCap.lines[0].speed - 1.40) < 1e-6);
        CHECK(higherCap.lines[0].spedUp);
        CHECK(!higherCap.lines[0].tooLong);
    }
}

void testEditorOneUndoStep(const QString& dir)
{
    std::printf("editor addDubTrack one undo step\n");
    const QString wav = dir + "/orig.wav";
    writeWav(wav, 22050, 0.0, 6.0);
    const QString voiceWav = dir + "/voice.wav";
    writeWav(voiceWav, 22050, 0.1, 1.0);

    Project project;
    Selection sel;
    Editor editor(&project, &sel);
    project.setFormat({1920, 1080, {25, 1}});
    MediaInfo origInfo;
    origInfo.path = wav;
    origInfo.name = "orig.wav";
    origInfo.length = 150;
    origInfo.hasAudio = true;
    project.addMedia(origInfo);
    editor.placeSourceRange(wav, 0, 149, 0, 0);
    const int beforeTracks = int(project.timeline().audio.size());
    CHECK(beforeTracks >= 1);
    CHECK(!Keys::animated(project.timeline().audio[0].clips[0], AnimParam::Volume));

    Clip voiceClip;
    voiceClip.kind = ClipKind::Media;
    voiceClip.mediaPath = voiceWav;
    voiceClip.start = 25;
    voiceClip.in = 0;
    voiceClip.out = 29;
    const Ducking::Params params = Ducking::defaults(25.0);
    const Ducking::Ranges ranges{{25, 55}};

    const int undoBefore = project.undoStack()->index();
    int ducked = 0;
    const int newTrack = editor.addDubTrack("Nachsprechen (Englisch)", {voiceClip}, ranges, params,
                                            "Nachsprechen (Englisch)", &ducked);
    CHECK_EQ(newTrack, beforeTracks);
    CHECK_EQ(ducked, 1);
    CHECK_EQ(project.undoStack()->index(), undoBefore + 1);
    CHECK_EQ(int(project.timeline().audio.size()), beforeTracks + 1);
    CHECK_EQ(project.timeline().audio[newTrack].name, QString("Nachsprechen (Englisch)"));
    CHECK_EQ(int(project.timeline().audio[newTrack].clips.size()), 1);
    CHECK(Keys::animated(project.timeline().audio[0].clips[0], AnimParam::Volume));

    // One undo removes the dub track AND restores the original audio's un-ducked volume
    project.undoStack()->undo();
    CHECK_EQ(int(project.timeline().audio.size()), beforeTracks);
    CHECK(!Keys::animated(project.timeline().audio[0].clips[0], AnimParam::Volume));
}

void testCliOpDub(const QString& dir, const QString& voice, const QString& log)
{
    std::printf("cli op dub + prepareSpeech\n");
    // Original background sound on A1 (15 s = 375 frames at 25 fps)
    const QString origWav = dir + "/original.wav";
    writeWav(origWav, 22050, 0.0, 15.0);

    const QString path = dir + "/DubProject.schneidi";
    ProjectData d;
    d.format = {1920, 1080, {25, 1}};
    d.timeline.video.resize(1);
    d.timeline.audio.resize(1);
    MediaInfo origMedia;
    origMedia.path = origWav;
    origMedia.name = "original.wav";
    origMedia.length = 375;
    origMedia.hasAudio = true;
    d.media << origMedia;
    Clip origClip;
    origClip.id = 1;
    origClip.kind = ClipKind::Media;
    origClip.mediaPath = origWav;
    origClip.start = 0;
    origClip.in = 0;
    origClip.out = 374;
    d.timeline.audio[0].clips << origClip;

    // ST1: original subtitles, ST2: translated track ("Englisch") to dub
    SubtitleTrack st1;
    st1.name = "Deutsch";
    st1.enabled = true;
    st1.cues << SubtitleCue{10, 0, 50, "Hallo"};

    SubtitleTrack st2;
    st2.name = "Englisch";
    st2.enabled = false;
    // fakePiper length at speed 1.0 = 0.4 + 0.06 * chars (seconds):
    // Cue 1: 9 chars -> 0.94 s (~24 frames), room = 100 frames (4.0 s) -> fits at 1.0x
    // Cue 2: 48 chars -> 3.28 s (~82 frames), room = 75 frames (3.0 s) -> sped up to 1.10x (fits!)
    // Cue 3: 60 chars -> 4.00 s (~100 frames), room = 50 frames (2.0 s) -> 100/50 = 2.0 > 1.25 -> 1.25x & too long!
    // Cue 4 (last): duplicate of Cue 1 ("Hi there."), room = 50 + 25 = 75 frames -> cached!
    st2.cues << SubtitleCue{20, 0, 50, "Hi there."}
             << SubtitleCue{21, 100, 140, "This line is a little bit longer than three sec."}
             << SubtitleCue{22, 175, 200, "This line is way too long to ever fit even at max speed now."}
             << SubtitleCue{23, 225, 275, "Hi there."};
    d.timeline.subtitles << st1 << st2;

    QFile f(path);
    if (!CHECK(f.open(QIODevice::WriteOnly))) return;
    f.write(ProjectFile::toJson(d, path));
    f.close();

    const auto run = [&](const QJsonArray& ops) {
        const Cli::Command* cmd = Cli::find("edit");
        Cli::Context ctx;
        try {
            return cmd->run(Cli::normalize(*cmd, QJsonObject{{"project", path}, {"ops", ops}}), ctx);
        } catch (const Cli::Error& e) {
            return QJsonObject{{"error", e.code + ": " + e.message}};
        }
    };

    // Validation errors
    CHECK(run({QJsonObject{{"op", "dub"}, {"voice", voice}}}).value("error").toString().startsWith("BAD_ARGUMENT"));
    CHECK(run({QJsonObject{{"op", "dub"}, {"track", "ST9"}, {"voice", voice}}})
              .value("error")
              .toString()
              .startsWith("BAD_ARGUMENT"));
    CHECK(run({QJsonObject{{"op", "dub"}, {"track", "ST2"}, {"voice", voice}, {"max_speed", 2.0}}})
              .value("error")
              .toString()
              .startsWith("BAD_ARGUMENT"));
    CHECK(run({QJsonObject{{"op", "dub"}, {"track", "ST2"}, {"voice", voice}, {"max_speed", 0.5}}})
              .value("error")
              .toString()
              .startsWith("BAD_ARGUMENT"));

    // Run dub on ST2
    QFile::remove(log);
    QJsonObject o = run({QJsonObject{{"op", "dub"}, {"track", "ST2"}, {"voice", voice}}});
    if (!CHECK(!o.contains("error"))) {
        std::cerr << qPrintable(o.value("error").toString()) << "\n";
        return;
    }
    const QString notes = QJsonDocument(o.value("notes").toArray()).toJson();
    CHECK(notes.contains("4 lines, 2 sped up, 1 too long (cue numbers 3)"));

    // 3 unique natural texts (cue 4 reused cue 1's cached file) + 2 sped-up re-speaks = 5 piper calls
    CHECK_EQ(fakeRuns(log), 5);
    const QByteArray logged = readLog(log);
    CHECK(logged.contains("--length_scale|0.800|")); // 1 / 1.25 for cue 3
    CHECK(logged.contains("--length_scale|0.909|")); // 1 / 1.10 for cue 2

    // Inspect saved project
    ProjectData back;
    {
        QFile in(path);
        CHECK(in.open(QIODevice::ReadOnly));
        CHECK(ProjectFile::fromJson(in.readAll(), path, &back, nullptr));
    }
    if (!CHECK_EQ(int(back.timeline.audio.size()), 2)) return;
    // Original A1 audio got ducked under the voice lines
    if (CHECK_EQ(int(back.timeline.audio[0].clips.size()), 1)) {
        const Clip& a1 = back.timeline.audio[0].clips[0];
        CHECK(Keys::animated(a1, AnimParam::Volume));
        bool hasDuckedKey = false;
        for (const Keyframe& k : a1.keys.value(AnimParam::Volume))
            if (k.value <= -11.0) hasDuckedKey = true;
        CHECK(hasDuckedKey);
    }
    // New dub track A2
    const Track& dubTrack = back.timeline.audio[1];
    CHECK_EQ(dubTrack.name, QString("Nachsprechen (Englisch)"));
    if (CHECK_EQ(int(dubTrack.clips.size()), 4)) {
        CHECK_EQ(dubTrack.clips[0].start, 0);
        CHECK_EQ(dubTrack.clips[1].start, 100);
        CHECK_EQ(dubTrack.clips[2].start, 175);
        CHECK_EQ(dubTrack.clips[3].start, 225);
        // Piper speed was used, NOT clip time-stretch
        for (const Clip& c : dubTrack.clips) CHECK(std::abs(c.speed - 1.0) < 1e-6);
        // Too-long clip 3 stops cleanly at clip 4's start (never moves clip 4 or splits after it)
        CHECK_EQ(dubTrack.clips[2].end(), 225);
        // Cue 1 and Cue 4 share the exact same cached WAV file
        CHECK_EQ(dubTrack.clips[0].mediaPath, dubTrack.clips[3].mediaPath);
    }

    // Second run with numeric track 2, duck:false, custom name -> 100% cache hit (0 new piper calls!)
    o = run({QJsonObject{{"op", "dub"}, {"track", 2}, {"voice", voice}, {"duck", false}, {"name", "Custom Dub"}}});
    CHECK(!o.contains("error"));
    CHECK_EQ(fakeRuns(log), 5);
    {
        QFile in(path);
        CHECK(in.open(QIODevice::ReadOnly));
        CHECK(ProjectFile::fromJson(in.readAll(), path, &back, nullptr));
    }
    if (CHECK_EQ(int(back.timeline.audio.size()), 3)) {
        CHECK_EQ(back.timeline.audio[2].name, QString("Custom Dub"));
        CHECK_EQ(int(back.timeline.audio[2].clips.size()), 4);
    }

    // prepareSpeech: delete cache, run prepareSpeech (simulating schneidi-cli before sending to app), verify opDub runs 0 piper calls
    QDir(Speech::folder(path)).removeRecursively();
    QFile::remove(log);
    const QJsonObject editArgs{{"project", path},
                               {"ops", QJsonArray{QJsonObject{{"op", "dub"}, {"track", "ST2"}, {"voice", voice}, {"duck", false}}}}};
    Cli::Context prepCtx;
    const QJsonObject prepared = Cli::detail::prepareSpeech(editArgs, prepCtx);
    CHECK_EQ(fakeRuns(log), 5);
    CHECK_EQ(prepared.value("ops").toArray().first().toObject().value("voice").toString(), voice);
    // Now executing the prepared op must hit cache 100% (no piper calls)
    o = run(prepared.value("ops").toArray());
    CHECK(!o.contains("error"));
    CHECK_EQ(fakeRuns(log), 5);
}

} // namespace

int main(int argc, char** argv)
{
    if (qEnvironmentVariableIsSet("SCHNEIDI_FAKE_PIPER")) {
        QCoreApplication app(argc, argv);
        return fakePiper(app.arguments());
    }
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("dub");
    Check::initEngine();
    std::setlocale(LC_NUMERIC, "C");
    QDir(Extensions::rootDir()).removeRecursively();
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();

    testPlanCore();
    testEditorOneUndoStep(tmp.path());

    // Fake piper + dummy voice file (same setup as test_speech.cpp)
    const QString log = tmp.filePath("piper.log");
    qputenv("SCHNEIDI_PIPER", QCoreApplication::applicationFilePath().toUtf8());
    qputenv("SCHNEIDI_FAKE_PIPER", log.toUtf8());
    const QString voice = tmp.filePath("en_US-test-medium.onnx");
    QFile(voice).open(QIODevice::WriteOnly);
    QFile(voice + ".json").open(QIODevice::WriteOnly);
    qputenv("SCHNEIDI_TTS_WORDS", "estimate");

    testCliOpDub(tmp.path(), voice, log);

    qunsetenv("SCHNEIDI_FAKE_PIPER");
    qunsetenv("SCHNEIDI_PIPER");
    QDir(Extensions::rootDir()).removeRecursively();
    return Check::result();
}
