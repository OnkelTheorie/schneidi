// SPDX-License-Identifier: AGPL-3.0-only
// The beat grid per section (core/Beats): songs made here from a kick, snare, hi-hats, an off-beat bass and pads whose
// true beats are known. One steady grid stays one grid with its values (also with a break, kicks left out over an
// off-beat bass, a half-time part, an intro of hi-hats); a jump by half a beat, a break after which the beat goes on
// elsewhere, a tempo change, two songs in one file and a slow drift get a grid each that holds the beats; a stretch
// without a beat is named. Then what reads the grids: the `beats` answer, its cache, snap_to_beat, the review sheet's
// cuts_off_beat, fit_music, the project file (one grid as before, several) and the beats of code clips.
#include "cli/Commands.h"
#include "cli/CommandsDetail.h"
#include "core/Beats.h"
#include "core/CodeTiming.h"
#include "core/MusicFit.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/TimelineOps.h"

#include "check.h"

#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QtEndian>

#include <cmath>
#include <cstring>
#include <functional>
#include <random>
#include <vector>

namespace {

constexpr int kRate = 48000;
constexpr double kPi = 3.14159265358979323846;

// What a bar plays
enum Part : unsigned { Kick = 1, Snare = 2, Hats = 4, Bass = 8, Pad = 16, HalfTime = 32, FourKicks = 64, Syncopated = 128, OffHats = 256 };
constexpr unsigned kDrums = Kick | Snare | Hats, kAll = kDrums | Bass | Pad;

struct Song {
    std::vector<float> s;
    std::vector<double> beats; // the true ones
    double t = 0.2;
    int bar = 0;
    std::mt19937 rng{11};

    void add(double t0, double len, const std::function<double(double)>& f)
    {
        const size_t a = size_t(std::llround(t0 * kRate)), n = size_t(len * kRate);
        if (s.size() < a + n) s.resize(a + n, 0.f);
        for (size_t i = 0; i < n; ++i) s[a + i] += float(f(double(i) / kRate));
    }
    double noise() { return std::uniform_real_distribution<double>(-1, 1)(rng); }
    void kick(double at)
    {
        add(at, 0.22, [&](double x) {
            return 0.6 * std::exp(-x / 0.07) * std::sin(2 * kPi * (50 * x + 3.5 * (1 - std::exp(-x / 0.025)))) + 0.15 * noise() * std::exp(-x / 0.003);
        });
    }
    void snare(double at)
    {
        add(at, 0.18, [&](double x) { return 0.4 * noise() * std::exp(-x / 0.05) + 0.4 * std::sin(2 * kPi * 190 * x) * std::exp(-x / 0.04); });
    }
    void hat(double at)
    {
        double last = 0;
        add(at, 0.05, [&](double x) { // noise with the lows taken out
            const double n = noise(), h = n - last;
            last = n;
            return 0.07 * h * std::exp(-x / 0.015);
        });
    }
    void bass(double at, double len, double f)
    {
        add(at, len, [&](double x) { return 0.28 * std::sin(2 * kPi * f * x) * std::min({1.0, x / 0.004, (len - x) / 0.01}); });
    }
    // `bars` bars of four beats at `bpm` (rising to `bpmTo`)
    void play(int bars, double bpm, unsigned parts, double bpmTo = 0)
    {
        for (int k = 0; k < bars * 4; ++k) {
            const double now = bpmTo > 0 ? bpm + (bpmTo - bpm) * k / (bars * 4) : bpm, beat = 60 / now;
            const int b = k % 4;
            beats.push_back(t);
            if (parts & FourKicks || (parts & Kick && b == 0) || (parts & Kick && b == 2 && !(parts & HalfTime))) kick(t);
            if (parts & Snare && (parts & HalfTime ? b == 2 : b % 2 == 1)) snare(t);
            if (parts & Hats) hat(t), hat(t + beat / 2);
            if (parts & OffHats) hat(t + beat / 2);
            if (parts & Bass) bass(t + beat / 2, beat * 0.45, bar % 2 ? 55 : 65);
            if (parts & Syncopated) // 3+3+2 eighths
                for (int e : {0, 3, 6})
                    if (e / 2 == b) bass(t + (e % 2) * beat / 2, beat * 0.7, 55);
            if (parts & Pad && b == 0)
                for (double f : {220.0, 277.2, 329.6})
                    add(t, 4 * beat, [&](double x) { return 0.03 * std::sin(2 * kPi * f * x) * std::min({1.0, x / 0.3, (4 * beat - x) / 0.3}); });
            t += beat;
            if (b == 3) ++bar;
        }
    }
    void rest(double seconds) { t += seconds; }
    Beats::Result analyze()
    {
        s.resize(std::max(s.size(), size_t(t * kRate)), 0.f);
        Beats::Features f(kRate);
        f.add(s.data(), int(s.size()));
        return Beats::analyze(f.take());
    }
};

// How far the true beats [from, to) seconds are from the grid at worst (the fold puts a beat a few ms into its attack)
double worst(const Song& song, const Beats::Result& r, double from = 0, double to = 1e9)
{
    double most = 0;
    for (double t : song.beats)
        if (t >= from && t < to) most = std::max(most, std::abs(Beats::beatTime(r, Beats::nearestBeat(r, t)) - t));
    return most;
}

bool holds(const char* what, const Song& song, const Beats::Result& r, int sections, double tolerance = 0.02)
{
    const double off = worst(song, r);
    const int found = std::max<int>(1, int(r.sections.size()));
    const bool ok = r.found && found == sections && off <= tolerance;
    std::printf("%s %s: %d section(s), worst beat %.0f ms off, %.2f BPM, confidence %.2f\n", ok ? "    ok" : "  FAIL", what, found, off * 1000, r.bpm,
                r.confidence);
    if (!ok)
        for (const Beats::Section& s : r.sections) std::printf("         from beat %d at %.3f s, period %.5f (%.2f)\n", s.first, s.phase, s.period, s.confidence);
    return ok;
}

// The grid of beats is one list: rising times, bars and phrases that belong together
void checkIndex(const Beats::Result& r)
{
    for (int k = 0; k < r.beats; ++k) {
        const double step = Beats::beatTime(r, k + 1) - Beats::beatTime(r, k);
        if (!CHECK(step > 0.4 * r.period && step < 1.8 * r.period)) std::printf("       beat %d at %.3f s, step %.3f\n", k, Beats::beatTime(r, k), step);
        CHECK_EQ(Beats::nearestBeat(r, Beats::beatTime(r, k)), k);
    }
    for (int b = 0; b < Beats::bars(r); ++b) {
        const int k = Beats::barBeat(r, b), next = Beats::barBeat(r, b + 1);
        CHECK_EQ(Beats::beatInBar(r, k), 0);
        CHECK_EQ(Beats::barAt(r, k), b);
        CHECK_EQ(Beats::barAt(r, next - 1), b);
        CHECK(next - k >= 2 && next - k < 9);
    }
    CHECK(Beats::barBeat(r, Beats::bars(r)) <= r.beats);
}

void testSteady()
{
    {
        Song song;
        song.play(8, 126, Hats | Pad), song.play(16, 126, kAll), song.play(8, 126, Pad | Hats), song.play(12, 126, kAll);
        const Beats::Result r = song.analyze();
        CHECK(holds("steady", song, r, 1));
        CHECK(std::abs(r.bpm - 126) < 0.03);
        CHECK(r.noBeat.empty());
        CHECK_EQ(int(r.drops.size()), 2); // after the intro and after the break
        // One grid: without the bands (nothing to look for jumps in) the same values to the last bit
        Beats::Features f(kRate);
        f.add(song.s.data(), int(song.s.size()));
        Beats::Values v = f.take();
        v.bands.clear();
        const Beats::Result plain = Beats::analyze(v);
        CHECK(plain.period == r.period && plain.phase == r.phase && plain.beats == r.beats && plain.downbeat == r.downbeat);
        CHECK(plain.barEnergyDb == r.barEnergyDb);
    }
    {
        Song song;
        song.play(12, 124, kAll), song.play(6, 124, Bass | Hats | Pad), song.play(12, 124, kAll);
        CHECK(holds("kicks left out over an off-beat bass", song, song.analyze(), 1));
    }
    {
        Song song;
        song.play(12, 124, FourKicks | Hats | Pad), song.play(12, 124, Bass | OffHats | Pad);
        CHECK(holds("the end only off-beat bass and hi-hats", song, song.analyze(), 1));
    }
    {
        Song song;
        song.play(8, 100, kDrums | Syncopated), song.play(8, 100, kDrums | HalfTime | Syncopated), song.play(8, 100, Syncopated | Pad), song.play(8, 100, kDrums | Bass);
        CHECK(holds("syncopated bass, half time", song, song.analyze(), 1));
    }
    {
        Song song;
        song.play(10, 140, kAll), song.play(1, 140, 0), song.play(3, 140, 0), song.play(10, 140, kAll);
        CHECK(holds("a silent break, then on in phase", song, song.analyze(), 1));
    }
    {
        Song song;
        song.play(8, 128, OffHats | Pad), song.play(20, 128, FourKicks | Bass | OffHats);
        CHECK(holds("an intro of off-beat hi-hats", song, song.analyze(), 1));
    }
}

void testSections()
{
    {
        Song song;
        song.play(18, 134, kAll);
        song.rest(30.0 / 134); // half a beat too much
        const double jump = song.t;
        song.play(14, 134, kAll);
        const Beats::Result r = song.analyze();
        CHECK(holds("half a beat too much", song, r, 2));
        checkIndex(r);
        if (CHECK_EQ(int(r.sections.size()), 2)) {
            CHECK(std::abs(r.sections[1].phase - jump) < 1.0);
            CHECK(std::abs(r.sections[1].period - 60.0 / 134) < 2e-4);
            CHECK(r.sections[0].confidence > 0.5 && r.sections[1].confidence > 0.5);
            CHECK(r.phase == r.sections[0].phase && r.period == r.sections[0].period);
        }
    }
    {
        Song song;
        song.play(12, 120, kAll), song.play(12, 140, kAll);
        const Beats::Result r = song.analyze();
        CHECK(holds("a tempo change", song, r, 2, 0.03));
        checkIndex(r);
    }
    {
        Song song;
        song.play(12, 110, kAll);
        song.rest(2.31 * 60 / 110);
        song.play(12, 110, kAll);
        const Beats::Result r = song.analyze();
        CHECK(holds("a break, then on elsewhere", song, r, 2));
        checkIndex(r);
    }
    {
        Song song;
        song.play(16, 92, kAll);
        song.rest(3.4);
        song.play(20, 150, FourKicks | Hats | Bass);
        CHECK(holds("two songs", song, song.analyze(), 2, 0.03));
    }
    for (const auto& [from, to] : {std::pair{100.0, 150.0}, std::pair{120.0, 80.0}, std::pair{150.0, 100.0}, std::pair{90.0, 135.0}}) { // 3:2 and 2:3
        Song song;
        song.play(16, from, kAll), song.play(16, to, kAll);
        CHECK(holds(qPrintable(QString("%1 to %2").arg(from).arg(to)), song, song.analyze(), 2, 0.03));
    }
    {
        // A long intro without a beat does not hide the tempo change after it (the longest weak stretch is the intro)
        Song song;
        for (double f : {220.0, 277.2, 329.6})
            song.add(0, 50, [&](double x) { return 0.05 * std::sin(2 * kPi * f * x) * std::min({1.0, x, 50 - x}); });
        song.rest(50);
        song.play(24, 120, kAll), song.play(10, 140, kAll);
        CHECK(holds("a long intro without a beat, then two tempos", song, song.analyze(), 2, 0.03));
    }
    {
        Song song;
        song.play(40, 118, kAll, 122);
        const Beats::Result r = song.analyze();
        CHECK(holds("a drift from 118 to 122", song, r, std::clamp<int>(int(r.sections.size()), 2, 6), 0.035));
        checkIndex(r);
    }
    {
        Song song;
        song.play(14, 125, kAll);
        const double from = song.t;
        for (double f : {220.0, 277.2, 329.6}) // a chord held, no attack
            song.add(from, 15, [&](double x) { return 0.05 * std::sin(2 * kPi * f * x) * std::min({1.0, x / 1.0, (15 - x) / 1.0}); });
        song.rest(15);
        const Beats::Result r = song.analyze();
        CHECK(holds("no beat at the end", song, r, 1));
        if (CHECK_EQ(int(r.noBeat.size()), 1)) {
            CHECK(std::abs(r.noBeat[0].from - from) < 2.5);
            CHECK(r.noBeat[0].to > from + 12);
        }
    }
}

} // namespace

// === readers
namespace {

QJsonObject run(const QString& name, const QJsonObject& raw)
{
    const Cli::Command* cmd = Cli::find(name);
    Cli::Context ctx;
    try {
        return cmd->run(Cli::normalize(*cmd, raw), ctx);
    } catch (const Cli::Error& e) {
        std::printf("%s: %s %s\n", qPrintable(name), qPrintable(e.code), qPrintable(e.message));
        return {{"failed", e.code}};
    }
}

bool writeWav(const QString& path, const std::vector<float>& mono)
{
    QByteArray b("RIFF");
    const auto le = [&b](quint32 v, int bytes) {
        for (int i = 0; i < bytes; ++i) b.append(char(v >> (8 * i) & 0xff));
    };
    const quint32 data = quint32(mono.size() * 2);
    le(36 + data, 4), b.append("WAVEfmt "), le(16, 4), le(1, 2), le(1, 2), le(kRate, 4), le(kRate * 2, 4), le(2, 2), le(16, 2);
    b.append("data"), le(data, 4);
    for (float v : mono) le(quint16(qint16(std::lround(std::clamp(v, -1.f, 1.f) * 32767))), 2);
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(b) == b.size();
}

void testReaders(const QTemporaryDir& dir)
{
    Song song;
    song.play(18, 134, kAll);
    song.rest(30.0 / 134);
    const double jump = song.t;
    song.play(14, 134, kAll);
    const Beats::Result r = song.analyze();
    const QString file = dir.filePath("song.wav");
    if (!CHECK(writeWav(file, song.s)) || !CHECK_EQ(int(r.sections.size()), 2)) return;
    const auto trueBeat = [&](double from) { return *std::lower_bound(song.beats.begin(), song.beats.end(), from); };

    // `beats`: the first grid in the fields scripts know, the sections beside it; the same from the cache
    const QJsonObject b = run("beats", {{"file", file}, {"beats", true}});
    const QJsonArray sections = b["sections"].toArray();
    if (!CHECK_EQ(sections.size(), 2)) return;
    CHECK_EQ(b["beat_phase"]["s"].toDouble(), sections[0]["first"].toDouble());
    CHECK_EQ(b["beat_period"]["s"].toDouble(), sections[0]["every"].toDouble());
    CHECK(std::abs(sections[1]["first"].toDouble() - jump) < 1);
    CHECK_EQ(sections[0]["until"].toDouble(), sections[1]["first"].toDouble());
    CHECK(sections[1]["confidence"].toDouble() > 0.5 && !b["sections_note"].toString().isEmpty());
    const QJsonArray all = b["beats"].toArray();
    int off = 0;
    for (double t : song.beats)
        if (!std::any_of(all.begin(), all.end(), [t](const QJsonValue& v) { return std::abs(v["s"].toDouble() - t) < 0.02; })) ++off;
    CHECK(off <= 1); // (the last one may lack its whole length)
    CHECK(run("beats", {{"file", file}, {"beats", true}}) == b);
    const std::optional<Beats::Result> kept = Cli::detail::cachedSongBeats(file, 0);
    CHECK(kept && kept->sections.size() == 2 && std::abs(Beats::beatTime(*kept, 100) - Beats::beatTime(r, 100)) < 0.005);
    // One grid: no word of sections
    {
        Song steady;
        steady.play(12, 120, kAll);
        const QString one = dir.filePath("steady.wav");
        CHECK(writeWav(one, steady.s));
        const QJsonObject s = run("beats", {{"file", one}});
        CHECK(s["bpm"].isDouble() && !s.contains("sections") && !s.contains("sections_note") && !s.contains("no_beat"));
    }

    // Cuts and hits onto the beat, before and after the jump
    const QString project = dir.filePath("p.schneidi");
    run("new", {{"project", project}, {"fps", 50}, {"width", 320}, {"height", 180}});
    const double t1 = trueBeat(10), t2 = trueBeat(jump + 6), t3 = trueBeat(jump + 12);
    const auto frame = [](double t) { return int(std::lround(t * 50)); };
    const auto load = [](const QString& path) {
        ProjectData d;
        QString error;
        CHECK(ProjectFile::load(path, &d, &error));
        return d.timeline;
    };
    QJsonArray ops{QJsonObject{{"op", "place"}, {"media", file}, {"at", 0}, {"track", "A2"}}};
    for (double t : {t1, t2, t3}) ops << QJsonObject{{"op", "title"}, {"text", "x"}, {"at", frame(t) + 4}, {"duration", 40}, {"track", "V1"}};
    CHECK(!run("edit", {{"project", project}, {"ops", ops}}).contains("failed"));
    CHECK(!run("edit", {{"project", project}, {"ops", QJsonArray{QJsonObject{{"op", "snap_to_beat"}, {"how", "move"}, {"music", "A2"}}}}}).contains("failed"));
    if (const Timeline tl = load(project); CHECK(!tl.video.isEmpty()) && CHECK_EQ(int(tl.video[0].clips.size()), 3)) {
        int i = 0;
        for (double t : {t1, t2, t3}) CHECK(std::abs(tl.video[0].clips[i++].start - frame(t)) <= 1);
    }
    // align takes the list of sections as it is
    {
        const QString kills = dir.filePath("kills.schneidi");
        run("new", {{"project", kills}, {"fps", 50}, {"width", 320}, {"height", 180}});
        const int at = frame(t2) - 40;
        run("edit", {{"project", kills}, {"ops", QJsonArray{QJsonObject{{"op", "place"}, {"media", file}, {"at", at}, {"in", 300}, {"out", 400}, {"track", "A1"}}}}});
        const Timeline before = load(kills);
        if (!CHECK(!before.audio.isEmpty() && before.audio[0].clips.size() == 1)) return;
        const int id = before.audio[0].clips[0].id;
        QJsonObject align{{"op", "align"}, {"events", QJsonArray{QJsonObject{{"clip", id}, {"source", 345}}}}, {"to", sections}};
        const QJsonObject done = run("edit", {{"project", kills}, {"ops", QJsonArray{align}}});
        CHECK(!done.contains("failed"));
        const Clip clip = load(kills).audio[0].clips[0];
        CHECK(std::abs(clip.start + 345 - clip.in - frame(t2)) <= 1);
        align["to"] = QJsonArray{QJsonObject{{"first", 1}, {"every", 0.5}}};
        CHECK_EQ(run("edit", {{"project", kills}, {"ops", QJsonArray{align}}})["failed"].toString(), QString("BAD_ARGUMENT"));
    }

    // A section says how many beats it has: half a beat before a jump there is none
    {
        const QString border = dir.filePath("border.schneidi");
        run("new", {{"project", border}, {"fps", 50}, {"width", 320}, {"height", 180}});
        run("edit", {{"project", border}, {"ops", QJsonArray{QJsonObject{{"op", "place"}, {"media", file}, {"at", 480}, {"in", 300}, {"out", 400}, {"track", "A1"}}}}});
        // Source 346 plays at 526: next to the beat that is not there (525), nearest is 537 or 538
        for (const bool counted : {false, true}) { // a list written by hand may have no number of beats
            QJsonObject one{{"first", 0}, {"every", 0.5}, {"until", 10.75}}, two{{"first", 10.75}, {"every", 0.5}, {"until", 20.75}};
            if (counted) one["beats"] = 21, two["beats"] = 20;
            const QJsonObject align{{"op", "align"}, {"events", QJsonArray{QJsonObject{{"clip", 1}, {"source", 346}}}}, {"to", QJsonArray{one, two}}};
            CHECK(!run("edit", {{"project", border}, {"ops", QJsonArray{align}}}).contains("failed"));
            const Clip clip = load(border).audio[0].clips[0];
            if (!CHECK(std::abs(clip.start + 346 - clip.in - 538) <= 1)) std::printf("       at %d\n", clip.start + 346 - clip.in);
            run("restore", {{"project", border}});
        }
        // The answer of `beats` rebuilds its own list of beats
        QVector<double> rebuilt;
        for (const QJsonValue& v : sections)
            for (int k = 0; k < v["beats"].toInt(); ++k) rebuilt << v["first"].toDouble() + k * v["every"].toDouble();
        CHECK_EQ(int(rebuilt.size()), int(all.size()));
        for (int i = 0; i < std::min(rebuilt.size(), all.size()); ++i) CHECK(std::abs(rebuilt[i] - all[i]["s"].toDouble()) < 0.004);
    }

    // The review sheet: cuts on the true beats of both halves are on the beat
    {
        const QString cuts = dir.filePath("cuts.schneidi");
        run("new", {{"project", cuts}, {"fps", 50}, {"width", 320}, {"height", 180}});
        QJsonArray list{QJsonObject{{"op", "place"}, {"media", file}, {"at", 0}, {"track", "A2"}}};
        const double end = trueBeat(56.5);
        const QString still = dir.filePath("still.png");
        QImage image(320, 180, QImage::Format_RGB32);
        image.fill(Qt::darkGreen);
        CHECK(image.save(still));
        double from = 0;
        for (double t : {t1, t2, t3, end}) {
            list << QJsonObject{{"op", "place"}, {"media", still}, {"at", frame(from)}, {"duration", frame(t) - frame(from)}, {"track", "V1"}};
            from = t;
        }
        CHECK(!run("edit", {{"project", cuts}, {"ops", list}}).contains("failed"));
        const QJsonObject sheet = run("render", {{"project", cuts}, {"out", dir.filePath("sheet.png")}, {"review", "sheet"}, {"beats_track", "A2"}, {"review_hits", false}});
        CHECK(sheet["marks"]["cuts"].toInt() >= 3);
        CHECK(sheet["marks"]["beats"].toInt() > 100);
        if (!CHECK(sheet["cuts_off_beat"].toArray().isEmpty()))
            std::printf("       %s\n", QJsonDocument(sheet["cuts_off_beat"].toArray()).toJson(QJsonDocument::Compact).constData());
    }

    // fit_music cuts on the bars of both halves
    {
        MusicFit::Options o;
        o.length = 30;
        const MusicFit::Plan plan = MusicFit::plan(r, double(song.s.size()) / kRate, o);
        CHECK(plan.ok && !plan.cuts.empty());
        for (const MusicFit::Cut& c : plan.cuts)
            for (double t : {c.from, c.to}) CHECK(std::abs(trueBeat(t - 0.03) - t) < 0.03);
    }

    // The lengths it takes from the tempo are those of the section they lie in
    {
        Beats::Result two;
        two.found = true;
        two.period = 0.75, two.bpm = 80, two.beats = 32 + 128;
        two.sections = {{0, 0, 0.75, 1, 0, 0}, {32, 24, 0.375, 1, 32, 8}};
        for (int i = 0; i < 40; ++i) two.barEnergyDb.push_back(i < 8 ? 2 * i - 40 : 0.5 * i - 28), two.barBassDb.push_back(-20);
        MusicFit::Options o;
        o.length = 40;
        o.end = MusicFit::End::Fade;
        CHECK_EQ(MusicFit::plan(two, 72, o).fadeOut, 3.0); // two bars of 160 BPM, where it ends
        o.length = 20;
        CHECK_EQ(MusicFit::plan(two, 72, o).fadeOut, 5.0);
        o.end = MusicFit::End::Natural;
        int early = 0, late = 0;
        for (double length : {30.0, 36.0, 45.0, 60.0, 63.0, 66.0, 69.0}) {
            o.length = length;
            const MusicFit::Plan plan = MusicFit::plan(two, 72, o);
            CHECK(plan.ok);
            for (const MusicFit::Cut& c : plan.cuts)
                if (c.levelDb > 3) CHECK_EQ(c.crossfade, c.from > 24 ? 0.75 : 1.5), ++(c.from > 24 ? late : early);
        }
        CHECK(late > 0);
        std::printf("    crossfades: %d in the first section, %d in the second\n", early, late);
    }

    // The project file and code clips: the grid of each half
    MediaInfo m;
    m.path = file;
    m.length = 3000;
    m.hasAudio = true;
    MediaBeats grid{0, r.period, r.phase, r.beats, r.downbeat};
    for (const Beats::Section& s : r.sections) grid.sections << BeatSection{s.first, s.period, s.phase, s.downbeat};
    m.beats << grid;
    ProjectData d;
    d.media << m;
    const QByteArray json = ProjectFile::toJson(d, dir.filePath("f.schneidi"));
    const auto reload = [&](const std::function<void(QJsonObject&)>& change) {
        QJsonObject root = QJsonDocument::fromJson(json).object();
        QJsonArray media = root["media"].toArray();
        QJsonObject o = media[0].toObject();
        QJsonObject g = o["beats"][0].toObject();
        change(g);
        o["beats"] = QJsonArray{g};
        media[0] = o;
        root["media"] = media;
        QFile f(dir.filePath("f.schneidi"));
        if (f.open(QIODevice::WriteOnly)) f.write(QJsonDocument(root).toJson());
        f.close();
        ProjectData back;
        QString error;
        CHECK(ProjectFile::load(f.fileName(), &back, &error) && back.media.size() == 1 && back.media[0].beats.size() == 1);
        return back.media.isEmpty() ? MediaBeats{} : back.media[0].beats.value(0);
    };
    CHECK(reload([](QJsonObject&) {}) == grid);
    MediaBeats first = grid;
    first.sections.clear();
    CHECK(reload([](QJsonObject& g) { g.remove("sections"); }) == first); // as written before sections
    CHECK(reload([](QJsonObject& g) { g["sections"] = QJsonArray{QJsonArray{0, 0.5, 1}, QJsonArray{0, 0.5, 2, 0}}; }) == first);
    CHECK(reload([](QJsonObject& g) { g["sections"] = QJsonArray{QJsonArray{0, 0.5, 1, 0}, QJsonArray{9, 0, 20, 0}}; }) == first);
    CHECK(reload([](QJsonObject& g) { g["sections"] = "x"; }) == first);
    CHECK(reload([&](QJsonObject& g) { g["sections"] = QJsonArray{g["sections"][0]}; }) == first); // one is none

    Timeline tl = emptyTimeline();
    TimelineOps::ensureTracks(tl, TrackKind::Video, 1);
    TimelineOps::ensureTracks(tl, TrackKind::Audio, 1);
    Clip code;
    code.id = 1;
    code.kind = ClipKind::Title;
    code.title.kind = TitleKind::Code;
    code.title.code.source = "x";
    code.out = 2849;
    Clip sound;
    sound.id = 2;
    sound.mediaPath = file;
    sound.out = 2849;
    tl.video[0].clips << code;
    tl.audio[0].clips << sound;
    const CodeTimesRef times = CodeTiming::timesOf(tl, {m}, 50, 1);
    int hit = 0, wanted = 0;
    for (double t : song.beats) {
        if (t >= 56.9) continue;
        ++wanted;
        for (const CodeTimes::Beat& x : times.data->beats) hit += std::abs(x.at - t * 50) <= 1.3;
    }
    CHECK_EQ(hit, wanted);
    int strong = 0;
    for (const CodeTimes::Beat& x : times.data->beats) strong += x.strong;
    CHECK(std::abs(strong - wanted / 4) <= 2);
}

} // namespace
// === end readers

int main(int argc, char** argv)
{
    Check::initEnv();
    QGuiApplication app(argc, argv);
    Check::initApp("beat_sections");
    Check::initEngine();
    QTemporaryDir dir;
    qputenv("XDG_DATA_HOME", dir.filePath("data").toUtf8());
    testSteady();
    testSections();
    testReaders(dir);
    return Check::result();
}
