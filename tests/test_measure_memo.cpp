// SPDX-License-Identifier: AGPL-3.0-only
// Measurements kept from an edit's rehearsal for the real run (engine/MeasureMemo.h): the same sound is a hit whatever
// ids the clips got, every change that is heard is a miss, a replay never measures, a canceled one is not kept.
#include "check.h"

#include "engine/AudioAnalysis.h"
#include "engine/MeasureMemo.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QTemporaryDir>

#include <functional>

namespace {

Timeline sound(const QString& file)
{
    Timeline tl;
    tl.video << Track{TrackKind::Video};
    tl.audio << Track{TrackKind::Audio} << Track{TrackKind::Audio};
    for (int i = 0; i < 2; ++i) {
        Clip c;
        c.id = i + 1;
        c.mediaPath = file;
        c.start = i * 50;
        c.in = 0;
        c.out = 49;
        tl.audio[i].clips << c;
    }
    return tl;
}

void compare()
{
    const Timeline a = sound("/a.wav");
    const auto same = [&](const std::function<void(Timeline&)>& change) {
        Timeline b = a;
        change(b);
        return MeasureMemo::sameSound(a, b) && MeasureMemo::sameSound(b, a);
    };
    CHECK(same([](Timeline&) {}));
    // Not heard
    CHECK(same([](Timeline& t) { t.audio[0].clips[0].id = 77; }));
    CHECK(same([](Timeline& t) { t.audio[0].clips[0].linkId = 5; }));
    CHECK(same([](Timeline& t) { t.audio[0].clips[0].groupId = 5; }));
    CHECK(same([](Timeline& t) { t.audio[0].name = "Voice"; t.audio[0].locked = true; }));
    CHECK(same([](Timeline& t) { t.video[0].clips << t.audio[0].clips; t.markers << 5; }));
    // Heard
    CHECK(!same([](Timeline& t) { t.audio[0].clips[0].volumeDb = -1; }));
    CHECK(!same([](Timeline& t) { t.audio[0].clips[0].start = 1; }));
    CHECK(!same([](Timeline& t) { t.audio[0].clips[0].mediaPath = "/b.wav"; }));
    CHECK(!same([](Timeline& t) { t.audio[0].clips[0].enabled = false; }));
    CHECK(!same([](Timeline& t) { t.audio[1].clips.clear(); }));
    CHECK(!same([](Timeline& t) { t.audio[1].volumeDb = -3; }));
    CHECK(!same([](Timeline& t) { t.audio[1].muted = true; }));
    CHECK(!same([](Timeline& t) { t.masterVolumeDb = 2; }));
    CHECK(!same([](Timeline& t) { t.masterLimiter = !t.masterLimiter; }));
    CHECK(!same([](Timeline& t) { t.masterLimiterDb -= 1; }));
    CHECK(!same([](Timeline& t) { t.audioChannels = 6; }));
    // Inside a compound clip
    const auto nested = [&](double db, bool heard = true) {
        Timeline t = a;
        NestedTimelines n;
        n[3] = sound("/a.wav");
        n[3].audio[0].volumeDb = db;
        if (heard) {
            t.audio[1].clips[0].kind = ClipKind::Compound;
            t.audio[1].clips[0].sequenceId = 3;
        }
        t.nested = std::make_shared<const NestedTimelines>(n);
        return t;
    };
    CHECK(MeasureMemo::sameSound(nested(0), nested(0)));
    CHECK(!MeasureMemo::sameSound(nested(0), nested(-6)));
    CHECK(!MeasureMemo::sameSound(nested(0), a));
    // A timeline of the project that nothing here plays
    CHECK(MeasureMemo::sameSound(nested(0, false), nested(-6, false)));
    CHECK(MeasureMemo::sameSound(nested(0, false), a));
}

void keep()
{
    using Mode = MeasureMemo::Mode;
    const Timeline tl = sound("/a.wav");
    int runs = 0;
    const auto measure = [&](const QByteArray& what, const Timeline& t) {
        return MeasureMemo::of(what, t, [&] { return ++runs; });
    };
    CHECK_EQ(measure("x", tl), 1); // no scope: measures each time
    CHECK_EQ(measure("x", tl), 2);
    MeasureMemo memo;
    {
        const MeasureMemo::Scope record(&memo, Mode::Record);
        CHECK_EQ(measure("x", tl), 3);
        CHECK_EQ(measure("x", tl), 3);
        CHECK_EQ(measure("y", tl), 4);
    }
    const auto missing = [&](const QByteArray& what, const Timeline& t) {
        try {
            measure(what, t);
        } catch (const MeasureMemo::Missing&) {
            return true;
        }
        return false;
    };
    {
        const MeasureMemo::Scope replay(&memo, Mode::Replay);
        CHECK_EQ(measure("x", tl), 3);
        CHECK_EQ(measure("y", tl), 4);
        CHECK(missing("z", tl));
        Timeline other = tl;
        other.audio[0].volumeDb = -2;
        CHECK(missing("x", other));
    }
    CHECK_EQ(runs, 4);
    // Canceled while it measures: what came out is of a part of the sound
    std::atomic<bool> cancel{false};
    MeasureMemo part;
    bool stopped = false;
    try {
        const MeasureMemo::Scope record(&part, Mode::Record, &cancel);
        MeasureMemo::of("x", tl, [&] {
            cancel = true;
            CHECK(MeasureMemo::canceled());
            return 1;
        });
    } catch (const MeasureMemo::Canceled&) {
        stopped = true;
    }
    CHECK(stopped);
    CHECK_EQ(part.size(), 0);
    CHECK(!MeasureMemo::canceled());
}

// Every measurement of AudioAnalysis: with a memo the value it has without one, then the kept one as long as the file is the same
void analysis(const QString& dir)
{
    const QString file = Check::makeMedia(dir + "/tone.wav", {"-f", "lavfi", "-i", "sine=frequency=300:duration=4", "-ac", "2"});
    if (!CHECK(!file.isEmpty())) return;
    const Timeline tl = sound(file);
    const Clip clip = tl.audio[0].clips[0];
    ProjectFormat f;
    f.rate = FrameRate{25, 1};
    const auto all = [&] {
        std::vector<double> v;
        v.push_back(AudioAnalysis::clipPeakDb(f, clip).value_or(1));
        v.push_back(AudioAnalysis::clipLoudness(f, clip).value_or(AudioAnalysis::Loudness{}).integrated);
        std::vector<float> peaks;
        v.push_back(AudioAnalysis::timelineLoudness(f, tl, 0, 100, {}, &peaks).value_or(AudioAnalysis::Loudness{}).integrated);
        v.push_back(double(peaks.size()));
        v.push_back(AudioAnalysis::timelineLoudness(f, tl, 0, 100).value_or(AudioAnalysis::Loudness{}).truePeakDb);
        v.push_back(AudioAnalysis::timelineLoudness(f, tl, 0, 60).value_or(AudioAnalysis::Loudness{}).integrated);
        for (const auto& p : {AudioAnalysis::clipFramePeaks(f, clip), AudioAnalysis::timelineFramePeaks(f, tl, 0, 100)}) {
            v.push_back(p ? double(p->size()) : -1);
            v.push_back(p && !p->empty() ? double(p->at(p->size() / 2)) : -1);
        }
        for (const std::vector<double>& b : AudioAnalysis::loudnessBlocks(f, tl, {{0, 40}, {50, 100}})) {
            v.push_back(double(b.size()));
            v.push_back(b.empty() ? 1 : b.front());
        }
        return v;
    };
    const std::vector<double> plain = all();
    CHECK(plain[0] < 0 && plain[0] > -60);
    CHECK(plain[1] < 0 && plain[1] > -60);
    MeasureMemo memo;
    {
        const MeasureMemo::Scope record(&memo, MeasureMemo::Mode::Record);
        CHECK(all() == plain);
    }
    const MeasureMemo::Scope replay(&memo, MeasureMemo::Mode::Replay);
    CHECK(all() == plain); // (a replay that measured would throw)
    // The file written anew: another sound
    CHECK(QFile::resize(file, QFileInfo(file).size() - 4000));
    bool missed = false;
    try {
        all();
    } catch (const MeasureMemo::Missing&) {
        missed = true;
    }
    CHECK(missed);
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QCoreApplication app(argc, argv);
    compare();
    keep();
    if (!Check::haveFfmpeg()) return Check::result();
    QTemporaryDir dir;
    analysis(dir.path());
    return Check::result();
}
