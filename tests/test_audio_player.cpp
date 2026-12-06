// SPDX-License-Identifier: AGPL-3.0-only
// Own audio engine, step 5 (docs/archiv/plan-0.10-ton.md): Audio::Player plays live. The "speaker" is the file device
// (SCHNEIDI_AUDIO_DEVICE=file:…, 16-bit stereo in real time). A sine timeline is played, jumped in, dragged, changed
// live (clip volume = new mix, fader = live value), played at 2x, backwards and silent at 8x, then stopped – what
// the speaker got must have no step in the wave anywhere, the stop fades out, and nothing runs dry. The clock
// (position()) must say which sample the speaker is playing right now.

#include "check.h"
#include "timer_resolution.h"

#include "core/Loudness.h"
#include "engine/audio/Player.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QStringList>
#include <QTemporaryDir>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace {

constexpr int kRate = 48000;
const FrameRate kFps{30, 1};

Clip mk(int id, const QString& path, int start, int in, int out)
{
    Clip c;
    c.id = id;
    c.mediaPath = path;
    c.start = start;
    c.in = in;
    c.out = out;
    return c;
}

int64_t frameStart(int f) { return int64_t(f) * kRate / 30; }

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// Watches the speaker file: when each block was handed over (file size, ns)
struct Speaker {
    QString path;
    QElapsedTimer clock;
    std::atomic<bool> stop{false};
    std::vector<std::pair<qint64, qint64>> writes;
    std::thread thread;
    void start()
    {
        clock.start();
        thread = std::thread([this] {
            qint64 last = -1;
            qint64 previousPoll = clock.nsecsElapsed();
            while (!stop) {
                const qint64 size = QFileInfo(path).size();
                const qint64 now = clock.nsecsElapsed();
                if (size != last) {
                    // The write happened between these two polls.
                    writes.emplace_back(size, previousPoll + (now - previousPoll) / 2);
                    last = size;
                }
                previousPoll = now;
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        });
    }
    void finish()
    {
        stop = true;
        thread.join();
    }
    // Sample of the file heard at `ns` (a block counts as heard from its handing over, sample by sample)
    double sampleAt(qint64 ns) const
    {
        for (size_t i = writes.size(); i-- > 1;)
            if (writes[i].second <= ns) {
                const double start = writes[i - 1].first / 4.0, end = writes[i].first / 4.0;
                return std::min(end, start + (ns - writes[i].second) * 1e-9 * kRate);
            }
        return 0;
    }
};

} // namespace

int main(int argc, char** argv)
{
    [[maybe_unused]] Check::MillisecondTimerResolution timerResolution;
    Check::initEnv();
    QTemporaryDir tmp;
    Speaker speaker;
    speaker.path = tmp.filePath("speaker.raw");
    qputenv("SCHNEIDI_AUDIO_DEVICE", ("file:" + QDir::toNativeSeparators(speaker.path)).toLocal8Bit());
    QCoreApplication app(argc, argv);
    Check::initApp("audio_player");
    if (!Check::haveFfmpeg()) return Check::skip("ffmpeg nicht gefunden");
    if (!CHECK(tmp.isValid())) return Check::result();

    QStringList tones;
    for (int f : {440, 620}) {
        tones << Check::makeMedia(tmp.filePath(QString("sine%1.wav").arg(f)),
                                  {"-f", "lavfi", "-i",
                                   QString("aevalsrc=0.5*sin(2*PI*%1*t)|0.5*sin(2*PI*%1*t):s=48000:d=12").arg(f),
                                   "-c:a", "pcm_s16le"});
        if (!CHECK(!tones.last().isEmpty())) return Check::result();
    }
    // 0-4 s 440 Hz, 4-8 s 620 Hz, 8-12 s 440 Hz (odd in points)
    Timeline tl;
    tl.audio.resize(1);
    tl.audio[0].clips << mk(1, tones[0], 0, 7, 126) << mk(2, tones[1], 120, 33, 152) << mk(3, tones[0], 240, 201, 320);

    SharedLoudness loudness;
    loudness.active = true;
    Audio::Player::Options opt;
    opt.buffer = 960; // two periods of exactly 10 ms
    auto player = std::make_unique<Audio::Player>(opt);
    player->setLoudness(&loudness);
    player->setTimeline(tl, kFps);
    CHECK(!player->playing());

    // 1. Play from the start; the clock against the speaker
    speaker.start();
    player->play(0, 1.0);
    sleepMs(40);
    const double held = player->position();
    CHECK_EQ(held, 0.0); // stands until the picture is ready
    player->release();
    std::vector<std::pair<qint64, double>> readings; // (ns, clock)
    for (int i = 0; i < 12; ++i) {
        sleepMs(40);
        readings.emplace_back(speaker.clock.nsecsElapsed(), player->position());
    }
    const std::vector<float> levels = player->takeLevels();
    // 2. Jumps
    player->play(double(frameStart(200)), 1.0);
    player->release();
    sleepMs(500);
    player->play(double(frameStart(40)), 1.0);
    player->release();
    sleepMs(400);
    // 3. Dragging the playhead while playing: silent until released
    player->setMuted(true);
    for (int i = 0; i < 12; ++i) {
        player->play(double(frameStart(150 + i * 2)), 1.0);
        player->release();
        sleepMs(30);
    }
    player->setMuted(false);
    sleepMs(500);
    // 4. Inspector: clip volume (a new mix), 5. mixer fader (live value)
    tl.audio[0].clips[1].volumeDb = -6;
    player->setTimeline(tl, kFps);
    sleepMs(300);
    tl.audio[0].volumeDb = -3;
    player->setTimeline(tl, kFps);
    sleepMs(300);
    // 6. Shuttle: 2x, backwards, 2x backwards, 8x (silent)
    player->play(player->position(), 2.0);
    player->release();
    sleepMs(400);
    player->play(player->position(), -1.0);
    player->release();
    sleepMs(700);
    player->play(player->position(), -2.0);
    player->release();
    sleepMs(300);
    const double before8 = player->position();
    player->play(before8, 8.0);
    player->release();
    sleepMs(300);
    const double after8 = player->position();
    // 7. Normal again, then stop
    player->play(player->position(), 1.0);
    player->release();
    sleepMs(400);
    player->pause();
    const double stopped = player->position();
    sleepMs(300);
    CHECK_EQ(player->position(), stopped); // the clock stands while stopped
    const Audio::Player::Stats stats = player->stats();
    player.reset();
    speaker.finish();

    std::printf("Gerät: Datei, %d Mischer gebaut, %d Live-Änderungen, %d Ausblendungen, %d Aussetzer\n", stats.mixers,
                stats.liveUpdates, stats.fadeOuts, stats.underruns);
    CHECK_EQ(stats.underruns, 0);
    CHECK_EQ(stats.mixers, 2);      // the first and the clip volume
    CHECK_EQ(stats.liveUpdates, 1); // the fader
    CHECK(stats.fadeOuts >= 8);
    // 8x ran silent with the clock: ~0.3 s at 8x = ~2.4 s
    std::printf("8x: Uhr %.2f s weiter\n", (after8 - before8) / kRate);
    CHECK(after8 - before8 > 1.5 * kRate && after8 - before8 < 3.5 * kRate);

    // Levels of the first stretch: track and master ~0.5 (sine at -6 dB)
    if (CHECK_EQ(int(levels.size()), 4)) {
        std::printf("Pegel: Spur %.3f/%.3f, Master %.3f/%.3f\n", levels[0], levels[1], levels[2], levels[3]);
        CHECK(std::abs(levels[0] - 0.5f) < 0.01f && std::abs(levels[1] - 0.5f) < 0.01f);
        CHECK(levels[2] > 0.49f && levels[2] < 0.53f);
    }
    {
        std::lock_guard<std::mutex> g(loudness.mutex);
        std::printf("Lautheit (nur Tempo 1): %.1f LUFS integriert über %.1f s\n", loudness.meter.integrated(),
                    loudness.meter.measuredSeconds());
        CHECK(loudness.meter.measuredSeconds() > 1.0);
    }

    QFile f(speaker.path);
    if (!CHECK(f.open(QIODevice::ReadOnly))) return Check::result();
    const QByteArray raw = f.readAll();
    const auto* s = reinterpret_cast<const int16_t*>(raw.constData());
    const qsizetype frames = raw.size() / 4;
    std::printf("Lautsprecher: %.2f s\n", frames / double(kRate));

    // The clock: the speaker plays sample n of the file = timeline sample n - first (playback 1 starts at 0 and
    // runs without a jump); readings within 1 ms (+ polling of the file). Now and then a thread of the file device or
    // of the polling wakes late (seen once in 10 runs: 5 ms) – the median must be exact, the worst within 8 ms
    qsizetype first = 0;
    while (first < frames && s[first * 2] == 0) ++first;
    --first; // the sine starts with 0
    double worst = 0;
    std::vector<double> devs;
    for (const auto& [ns, clock] : readings) {
        const double heard = speaker.sampleAt(ns) - double(first);
        devs.push_back(std::abs(clock - heard));
        worst = std::max(worst, devs.back());
        if (qEnvironmentVariableIsSet("SCHNEIDI_TEST_VERBOSE"))
            std::printf("  %.1f ms: Uhr %.0f, gehört %.0f\n", ns / 1e6, clock, heard);
    }
    std::sort(devs.begin(), devs.end());
    const double median = devs[devs.size() / 2];
    std::printf("Uhr: Ton beginnt nach %.1f ms Stille, Abweichung Median %.2f ms, größte %.2f ms\n",
                first * 1000.0 / kRate, median * 1000 / kRate, worst * 1000 / kRate);
    CHECK(median < kRate / 1000.0);
    CHECK(worst < kRate / 1000.0 * 8);

    // No step: a 620-Hz sine at 0.5 at 2x changes its slope by < 450 per sample (s16); clicks are > 5000
    int clicks = 0, largest = 0;
    qsizetype largestAt = 0;
    for (qsizetype i = 2; i < frames; ++i)
        for (int c = 0; c < 2; ++c) {
            const int d2 = std::abs(s[i * 2 + c] - 2 * s[(i - 1) * 2 + c] + s[(i - 2) * 2 + c]);
            if (d2 > largest) {
                largest = d2;
                largestAt = i;
            }
            if (d2 > 1500) {
                if (clicks < 5) std::printf("       Sprung in der Welle bei %.3f s: %d\n", i / double(kRate), d2);
                ++clicks;
                i += 480;
            }
        }
    std::printf("Größte Krümmung %d bei %.3f s\n", largest, largestAt / double(kRate));
    CHECK_EQ(clicks, 0);

    // Stop: fades out within 5 ms (the last sounding 2 ms are much quieter than the sine before them)
    qsizetype last = frames - 1;
    while (last > 0 && std::abs(s[last * 2]) < 300) --last;
    auto peak = [&](qsizetype from, qsizetype to) {
        int p = 0;
        for (qsizetype i = std::max<qsizetype>(0, from); i <= to; ++i) p = std::max(p, std::abs(int(s[i * 2])));
        return p;
    };
    const int tail = peak(last - 96, last), before = peak(last - 2400, last - 1440);
    std::printf("Stopp: letzte 2 ms Spitze %d, 30–50 ms davor %d\n", tail, before);
    CHECK(before > 8000 && tail < before / 2);

    // 8. The device vanishes while playing (it stops calling back without a word, like a chosen PulseAudio output
    // whose card goes away): the watchdog reopens and the clock runs on; new settings reopen at once.
    player.reset();
    qputenv("SCHNEIDI_AUDIO_DEVICE", "null:stall=500");
    auto lost = std::make_unique<Audio::Player>(opt);
    lost->setTimeline(tl, kFps);
    lost->play(0, 1.0);
    lost->release();
    sleepMs(1200);
    const double afterLoss = lost->position();
    sleepMs(500);
    const double later = lost->position();
    std::printf("Gerät weg: Uhr nach 1,2 s bei %.3f s, 0,5 s später +%.3f s, %d× neu geöffnet\n", afterLoss / kRate,
                (later - afterLoss) / kRate, lost->stats().reopens);
    CHECK_EQ(lost->stats().reopens, 1);
    CHECK(afterLoss > 0.7 * kRate && afterLoss < 1.2 * kRate); // stood ~0.25 s
    CHECK(std::abs(later - afterLoss - 0.5 * kRate) < 0.05 * kRate);
    lost->setDevice(1920, QString(), QString());
    sleepMs(500);
    const double changed = lost->position();
    CHECK(std::abs(changed - later - 0.5 * kRate) < 0.1 * kRate);
    CHECK_EQ(lost->stats().reopens, 1); // a settings change is no vanished device
    CHECK(lost->playing());

    // 9. A slow driver (headphones plugged in: the watchdog reopens for a second) never blocks play() – it runs on the
    // UI thread at every start, jump and scrub step
    lost.reset();
    qputenv("SCHNEIDI_AUDIO_DEVICE", "null:slow=1500");
    auto slow = std::make_unique<Audio::Player>(opt);
    slow->setTimeline(tl, kFps);
    slow->play(0, 1.0); // the first open: once
    slow->release();
    slow->setDevice(1920, QString(), QString()); // the watchdog reopens (1.5 s)
    sleepMs(300);
    QElapsedTimer jump;
    jump.start();
    slow->play(48000, 1.0);
    const double jumpMs = jump.nsecsElapsed() / 1e6;
    std::printf("Sprung während das Gerät 1,5 s lang öffnet: %.1f ms\n", jumpMs);
    CHECK(jumpMs < 200);
    CHECK(slow->playing());
    slow.reset();

    // 10. Jumps and stops faster than the 5-ms fade on a device with short periods (64 samples, like a low-latency
    // PipeWire/WASAPI): each one arrives while the fade of the one before is still running. The fade goes on from its
    // gain – before, a jump during a fade-out dropped the rest of it (sound broke off from half level) and one during
    // a fade-in faded out from full level (a step up).
    const QString quickPath = tmp.filePath("quick.raw");
    qputenv("SCHNEIDI_AUDIO_DEVICE", ("file:" + QDir::toNativeSeparators(quickPath)).toLocal8Bit());
    Audio::Player::Options shortOpt;
    shortOpt.buffer = 128;
    auto quick = std::make_unique<Audio::Player>(shortOpt);
    quick->setTimeline(tl, kFps);
    quick->play(0, 1.0);
    quick->release();
    sleepMs(300);
    // Rounds of 60 commands until at least 10 of them arrived as fades (a loaded machine runs the device thread late
    // and it takes several commands as one: the case to test did not happen yet, which is no pass), at most 8 rounds
    for (int round = 0; round < 8 && (round == 0 || quick->stats().fadeOuts < 10); ++round)
        for (int i = 0; i < 60; ++i) {
            if (i % 5 == 4) quick->pause();
            else quick->play(double(frameStart(20 + (i * 37 + round * 11) % 300)), 1.0);
            quick->release();
            sleepMs(1 + i % 4); // 1-4 ms: inside the fade-out, the fade-in, or after them
        }
    quick->play(double(frameStart(60)), 1.0);
    quick->release();
    sleepMs(200);
    quick->pause();
    sleepMs(100);
    const Audio::Player::Stats quickStats = quick->stats();
    quick.reset();
    QFile qf(quickPath);
    if (!CHECK(qf.open(QIODevice::ReadOnly))) return Check::result();
    const QByteArray qraw = qf.readAll();
    const auto* q = reinterpret_cast<const int16_t*>(qraw.constData());
    const qsizetype qframes = qraw.size() / 4;
    int quickClicks = 0, quickLargest = 0;
    for (qsizetype i = 2; i < qframes; ++i) {
        const int d2 = std::abs(q[i * 2] - 2 * q[(i - 1) * 2] + q[(i - 2) * 2]);
        quickLargest = std::max(quickLargest, d2);
        if (d2 > 1500) {
            if (quickClicks < 5) std::printf("       Sprung in der Welle bei %.3f s: %d\n", i / double(kRate), d2);
            ++quickClicks;
        }
    }
    std::printf("Schnelle Sprünge: %.2f s Ton, %d Ausblendungen, %d Aussetzer, größte Krümmung %d\n",
                qframes / double(kRate), quickStats.fadeOuts, quickStats.underruns, quickLargest);
    CHECK(quickStats.fadeOuts >= 10);
    CHECK_EQ(quickClicks, 0);

    // 11. The feeder falls behind (a starved computer): the sound runs dry and comes back - faded out and in, never
    // broken off (an underrun was a hard stop and a hard start: two clicks)
    const QString starvedPath = tmp.filePath("starved.raw");
    qputenv("SCHNEIDI_AUDIO_DEVICE", ("file:" + QDir::toNativeSeparators(starvedPath)).toLocal8Bit());
    auto starved = std::make_unique<Audio::Player>();
    starved->setTimeline(tl, kFps);
    starved->play(double(frameStart(10)), 1.0);
    starved->release();
    sleepMs(300);
    for (int n = 0; n < 3; ++n) { // three gaps, at different places in the device's periods
        starved->stallFeedForTest(150 + 37 * n);
        sleepMs(450);
    }
    // pause() reports the dropouts in the log (the user's only trace of a click); the feeder and watchdog threads
    // may log at the same time
    static QStringList starvedLog;
    static std::mutex starvedLogMutex;
    const QtMessageHandler previousHandler =
        qInstallMessageHandler([](QtMsgType, const QMessageLogContext&, const QString& m) {
            std::lock_guard<std::mutex> lock(starvedLogMutex);
            starvedLog << m;
        });
    starved->pause();
    qInstallMessageHandler(previousHandler);
    sleepMs(100);
    const Audio::Player::Stats starvedStats = starved->stats();
    CHECK(starvedLog.filter("Audio dropouts while playing").size() == 1);
    starved.reset();
    QFile sf(starvedPath);
    if (!CHECK(sf.open(QIODevice::ReadOnly))) return Check::result();
    const QByteArray sraw = sf.readAll();
    const auto* sv = reinterpret_cast<const int16_t*>(sraw.constData());
    const qsizetype sframes = sraw.size() / 4;
    int starvedClicks = 0, starvedLargest = 0;
    for (qsizetype i = 2; i < sframes; ++i) {
        const int d2 = std::abs(sv[i * 2] - 2 * sv[(i - 1) * 2] + sv[(i - 2) * 2]);
        starvedLargest = std::max(starvedLargest, d2);
        if (d2 > 1500) {
            if (starvedClicks < 5) std::printf("       Sprung in der Welle bei %.3f s: %d\n", i / double(kRate), d2);
            ++starvedClicks;
        }
    }
    std::printf("Ausgehungert: %.2f s Ton, %d Aussetzer, größte Krümmung %d\n", sframes / double(kRate),
                starvedStats.underruns, starvedLargest);
    CHECK(starvedStats.underruns >= 3); // the case happened
    CHECK_EQ(starvedClicks, 0);

    // 12. Backwards the track meters show every block: a chunk is mixed at once (8192 samples, ~170 ms), but its peaks
    // belong to the blocks it plays in (before, only the chunk's first block carried them: a meter flickering at ~6 Hz)
    qputenv("SCHNEIDI_AUDIO_DEVICE", "null");
    auto back = std::make_unique<Audio::Player>(opt);
    back->setTimeline(tl, kFps);
    back->play(double(frameStart(200)), -1.0);
    back->release();
    sleepMs(150);
    back->takeLevels();
    int polls = 0, lit = 0;
    for (int i = 0; i < 40; ++i) {
        sleepMs(20);
        const std::vector<float> lv = back->takeLevels();
        ++polls;
        if (lv.size() == 4 && lv[0] > 0.1f) ++lit; // the clip at -6 dB, the track at -3 dB (5.): ~0.18
    }
    std::printf("Rückwärts: Spurpegel in %d von %d Abfragen\n", lit, polls);
    CHECK(lit >= polls * 9 / 10);

    // 13. New file lengths (a file overwritten: reopenFiles() built the mix with the old length, the project measures
    // the new one later) build the mix anew; the same lengths or only new files do not
    QHash<QString, int> lengths{{tones[0], 360}, {tones[1], 360}};
    back->setFileLengths(lengths);
    sleepMs(100);
    const int builtBefore = back->stats().mixers;
    back->setFileLengths(lengths);
    lengths.insert(tmp.filePath("other.wav"), 50);
    back->setFileLengths(lengths);
    sleepMs(100);
    CHECK_EQ(back->stats().mixers, builtBefore);
    lengths[tones[1]] = 200;
    back->setFileLengths(lengths);
    sleepMs(100);
    std::printf("Neue Dateilänge: %d Mischer vorher, %d nachher\n", builtBefore, back->stats().mixers);
    CHECK_EQ(back->stats().mixers, builtBefore + 1);
    back.reset();

    // 14. The device ran dry while playing (the sound server starved): pause() doubles the buffer up to
    // kMaxAutoBuffer and hands the new size on; dropouts of the feeder alone change nothing
    {
        std::vector<int> grown;
        Audio::Player::Options o;
        o.buffer = 1024;
        o.bufferGrown = [&grown](int samples) { grown.push_back(samples); };
        Audio::Player grow(o);
        grow.setTimeline(tl, kFps);
        auto playLate = [&](bool late) {
            grow.play(double(frameStart(10)), 1.0);
            sleepMs(60);
            if (late) grow.lateCallbackForTest();
            grow.pause();
            sleepMs(150); // the watchdog reopens the device
        };
        playLate(false);
        CHECK_EQ(grow.stats().buffer, 1024);
        playLate(true);
        CHECK_EQ(grow.stats().buffer, 2048);
        playLate(true);
        playLate(true);
        CHECK_EQ(grow.stats().buffer, Audio::Player::kMaxAutoBuffer);
        CHECK(grown == (std::vector<int>{2048, 4096}));
        std::printf("Puffer nach Aussetzern: %d Samples\n", grow.stats().buffer);
    }

    // 15. Paused for Options::idleSuspendMs (Android: a started stream keeps the phone's audio server busy), the device
    // is stopped - nothing reaches the speaker, the watchdog does not take it for vanished - and play() starts it
    // again: the clock runs, no reopen. 0 (the desktop's default) never stops it.
    {
        CHECK_EQ(Audio::Player::Options{}.idleSuspendMs,
#ifdef Q_OS_ANDROID
                 2000
#else
                 0
#endif
        );
        const QString restPath = tmp.filePath("rest.raw");
        qputenv("SCHNEIDI_AUDIO_DEVICE", ("file:" + QDir::toNativeSeparators(restPath)).toLocal8Bit());
        Audio::Player::Options o;
        o.idleSuspendMs = 200;
        Audio::Player rest(o);
        rest.setTimeline(tl, kFps);
        rest.play(double(frameStart(10)), 1.0);
        rest.release();
        sleepMs(300);
        CHECK(!rest.stats().suspended); // playing: never
        rest.pause();
        sleepMs(100);
        CHECK(!rest.stats().suspended); // not idle long enough yet
        sleepMs(400);
        const Audio::Player::Stats paused = rest.stats();
        CHECK(paused.suspended);
        CHECK_EQ(paused.suspends, 1);
        const qint64 sizeStopped = QFileInfo(restPath).size();
        sleepMs(600); // longer than the watchdog's limit for a vanished device (250 ms)
        CHECK_EQ(QFileInfo(restPath).size(), sizeStopped);
        CHECK_EQ(rest.stats().reopens, 0);
        const double at = rest.position();
        rest.play(at, 1.0);
        rest.release();
        sleepMs(400);
        const Audio::Player::Stats resumed = rest.stats();
        std::printf("Ruhe: %d× angehalten, %d× wieder gestartet, Uhr nach dem Start %.2f s weiter, Lautsprecher %lld -> "
                    "%lld Bytes\n",
                    resumed.suspends, resumed.resumes, (rest.position() - at) / kRate, (long long)sizeStopped,
                    (long long)QFileInfo(restPath).size());
        CHECK(!resumed.suspended);
        CHECK_EQ(resumed.resumes, 1);
        CHECK_EQ(resumed.reopens, 0);
        CHECK(QFileInfo(restPath).size() > sizeStopped);
        CHECK(rest.position() - at > 0.2 * kRate);
        // Scrubbing while suspended starts it too
        rest.pause();
        sleepMs(500);
        CHECK(rest.stats().suspended);
        rest.scrub(double(frameStart(60)));
        sleepMs(30);
        CHECK(!rest.stats().suspended);
    }
    return Check::result();
}
