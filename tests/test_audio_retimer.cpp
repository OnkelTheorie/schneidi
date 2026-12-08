// SPDX-License-Identifier: AGPL-3.0-only
// Audio::Retimer on its own (test gap 7 of Dec 2026): before, only checked through the mixer against old references.
// A synthetic float WAV (channel 0: the sample index as a value, channel 1: a 440 Hz sine) at the output rate, so
// reverse at 100 % can be compared sample for sample. Covered: plain reverse is an exact copy backwards; a jump reads
// the same as a fresh retimer at the new place (interpolated and pitch-kept paths); reading past the file's end/start
// gives silence, never garbage; speed 2 without pitch correction doubles the pitch, with it keeps it.
#include "check.h"

#include "core/Types.h"
#include "engine/audio/Reader.h"
#include "engine/audio/Retimer.h"

#include <QCoreApplication>
#include <QFile>
#include <QTemporaryDir>

#include <cmath>
#include <cstring>
#include <vector>

namespace {

constexpr int kRate = 48000;
constexpr int kFps = 25;
constexpr double kSpf = double(kRate) / kFps; // 1920 samples per frame
constexpr int kFrames = 100;                  // 4 s
constexpr int64_t kSamples = int64_t(kFrames) * kRate / kFps;
constexpr double kHz = 440.0;

float indexValue(int64_t i) { return float(i) / float(kSamples); } // unique, exact in float for this length
float sineValue(int64_t i) { return float(0.5 * std::sin(2 * M_PI * kHz * double(i) / kRate)); }

// IEEE float stereo WAV
QString writeWav(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return {};
    const auto u32 = [&](quint32 v) { f.write(reinterpret_cast<const char*>(&v), 4); };
    const auto u16 = [&](quint16 v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    const quint32 data = quint32(kSamples * 2 * 4);
    f.write("RIFF");
    u32(4 + 26 + 12 + 8 + data);
    f.write("WAVE");
    f.write("fmt ");
    u32(18);
    u16(3); // IEEE float
    u16(2);
    u32(kRate);
    u32(kRate * 2 * 4);
    u16(2 * 4);
    u16(32);
    u16(0);
    f.write("fact");
    u32(4);
    u32(quint32(kSamples));
    f.write("data");
    u32(data);
    std::vector<float> frame(2);
    for (int64_t i = 0; i < kSamples; ++i) {
        frame[0] = indexValue(i);
        frame[1] = sineValue(i);
        f.write(reinterpret_cast<const char*>(frame.data()), 8);
    }
    return path;
}

struct Planar {
    std::vector<std::vector<float>> ch;
    std::vector<float*> ptr;
    explicit Planar(int n) : ch(2, std::vector<float>(size_t(n), -99.f)), ptr{ch[0].data(), ch[1].data()} {}
};

Clip clipOf(double speed, bool reverse, bool keepPitch)
{
    Clip c;
    c.in = 0;
    c.out = kFrames - 1;
    c.speed = speed;
    c.reverse = reverse;
    c.keepPitch = keepPitch;
    return c;
}

std::unique_ptr<Audio::Retimer> retimer(const QString& wav, const Clip& c)
{
    Audio::Reader::Options o;
    o.rate = kRate;
    auto reader = Audio::Reader::open(wav, 0, o);
    if (!reader) return {};
    return std::make_unique<Audio::Retimer>(std::move(reader), c, kFrames, kSpf);
}

Planar readAt(Audio::Retimer& r, int64_t mu, int n)
{
    Planar p(n);
    r.read(mu, n, p.ptr.data());
    return p;
}

bool allFinite(const Planar& p)
{
    for (const auto& c : p.ch)
        for (float v : c)
            if (!std::isfinite(v) || std::abs(v) > 4.f) return false;
    return true;
}

// Rising zero crossings per second of channel 1
double pitchOf(const Planar& p)
{
    const std::vector<float>& s = p.ch[1];
    int crossings = 0;
    for (size_t i = 1; i < s.size(); ++i)
        if (s[i - 1] < 0.f && s[i] >= 0.f) ++crossings;
    return crossings * double(kRate) / double(s.size());
}

double rms(const Planar& p)
{
    double sum = 0;
    for (float v : p.ch[1]) sum += double(v) * v;
    return std::sqrt(sum / double(p.ch[1].size()));
}

void testPlainReverse(const QString& wav)
{
    auto r = retimer(wav, clipOf(1.0, true, true));
    if (!CHECK(r)) return;
    CHECK_EQ(r->channels(), 2);
    // Material 0 = the file's last sample, read backwards, sample for sample
    const Planar a = readAt(*r, 0, 4096);
    bool exact = true;
    for (int i = 0; i < 4096; ++i) {
        exact = exact && a.ch[0][size_t(i)] == indexValue(kSamples - 1 - i);
        exact = exact && a.ch[1][size_t(i)] == sineValue(kSamples - 1 - i);
    }
    CHECK(exact);
    // A jump (forward and back) reads the same as from the start
    const Planar far = readAt(*r, 100000, 1000);
    CHECK_EQ(far.ch[0][0], indexValue(kSamples - 1 - 100000));
    const Planar again = readAt(*r, 0, 4096);
    CHECK(again.ch == a.ch);
    // Past the file's start (material beyond its length): silence, no garbage
    const Planar over = readAt(*r, kSamples - 500, 2000);
    CHECK(allFinite(over));
    CHECK_EQ(over.ch[0][0], indexValue(499));
    for (int i = 600; i < 2000; ++i)
        if (over.ch[0][size_t(i)] != 0.f || over.ch[1][size_t(i)] != 0.f) {
            CHECK(!"silence past the file's start");
            break;
        }
}

// The interpolated path (no pitch correction) and the stretcher: a jump gives what a fresh retimer reads there
void testJumpReadsLikeFresh(const QString& wav, bool keepPitch)
{
    const Clip c = clipOf(2.0, false, keepPitch);
    auto r = retimer(wav, c);
    auto fresh = retimer(wav, c);
    if (!CHECK(r && fresh)) return;
    readAt(*r, 0, 2048);
    readAt(*r, 2048, 2048); // reading on
    const int64_t target = 48000;
    const Planar jumped = readAt(*r, target, 4096);
    const Planar clean = readAt(*fresh, target, 4096);
    CHECK(allFinite(jumped));
    double diff = 0;
    for (int c2 = 0; c2 < 2; ++c2)
        for (int i = 0; i < 4096; ++i)
            diff = std::max(diff, double(std::abs(jumped.ch[size_t(c2)][size_t(i)] - clean.ch[size_t(c2)][size_t(i)])));
    CHECK(diff < 1e-4);
    if (diff >= 1e-4) std::printf("  jump vs fresh (keepPitch %d): max diff %g\n", int(keepPitch), diff);
}

void testSpeedAndPitch(const QString& wav)
{
    // Like tape: twice as fast, twice as high (440 -> 880 Hz), level kept
    {
        auto r = retimer(wav, clipOf(2.0, false, false));
        if (!CHECK(r)) return;
        const Planar p = readAt(*r, 4800, 24000); // 0.5 s of output from 0.1 s
        const double hz = pitchOf(p);
        CHECK(std::abs(hz - 2 * kHz) < 2 * kHz * 0.02);
        CHECK(std::abs(rms(p) - 0.5 / std::sqrt(2.0)) < 0.02);
        if (std::abs(hz - 2 * kHz) >= 2 * kHz * 0.02) std::printf("  tape pitch %g Hz\n", hz);
    }
    // Keep pitch: twice as fast, still 440 Hz
    {
        auto r = retimer(wav, clipOf(2.0, false, true));
        if (!CHECK(r)) return;
        readAt(*r, 0, 4800); // the stretcher primes
        const Planar p = readAt(*r, 4800, 24000);
        const double hz = pitchOf(p);
        CHECK(std::abs(hz - kHz) < kHz * 0.03);
        CHECK(rms(p) > 0.25);
        if (std::abs(hz - kHz) >= kHz * 0.03) std::printf("  kept pitch %g Hz\n", hz);
    }
    // Reading past the file's end at speed 2 (material 2 s = the whole 4 s file): silence, no garbage
    for (bool keep : {false, true}) {
        auto r = retimer(wav, clipOf(2.0, false, keep));
        if (!CHECK(r)) return;
        const Planar p = readAt(*r, int64_t(kSamples / 2) - 2000, 8000);
        CHECK(allFinite(p));
        float tail = 0;
        for (int i = 6000; i < 8000; ++i) tail = std::max(tail, std::abs(p.ch[1][size_t(i)]));
        CHECK(tail < 0.01f);
        if (tail >= 0.01f) std::printf("  past the end (keepPitch %d): %g\n", int(keep), double(tail));
    }
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QCoreApplication app(argc, argv);
    Check::initApp("audio_retimer");
    Check::initEngine();
    QTemporaryDir dir;
    if (!CHECK(dir.isValid())) return Check::result();
    const QString wav = writeWav(dir.filePath("index-sine.wav"));
    if (!CHECK(!wav.isEmpty())) return Check::result();
    testPlainReverse(wav);
    testJumpReadsLikeFresh(wav, false);
    testJumpReadsLikeFresh(wav, true);
    testSpeedAndPitch(wav);
    return Check::result();
}
