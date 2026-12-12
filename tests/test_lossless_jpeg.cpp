// SPDX-License-Identifier: AGPL-3.0-only
// Own lossless JPEG decoder (engine/LosslessJpeg): round trip against the small encoder in synth_dng.h for all seven
// predictors, 1-4 components, 8-16 bit and restart intervals; damaged, cut and lying streams never crash or hang.
#include "check.h"
#include "synth_dng.h"

#include "engine/LosslessJpeg.h"

#include <QCoreApplication>
#include <QElapsedTimer>

#include <cstdio>
#include <random>

namespace {

constexpr size_t kNoLimit = size_t(1) << 28;

const uint8_t* bytes(const QByteArray& b) { return reinterpret_cast<const uint8_t*>(b.constData()); }

std::optional<LosslessJpeg::Picture> decode(const QByteArray& b, size_t maxSamples = kNoLimit)
{
    return LosslessJpeg::decode(bytes(b), size_t(b.size()), maxSamples);
}

std::vector<uint16_t> picture(int w, int h, int nc, int precision, uint32_t seed)
{
    std::mt19937 rng(seed);
    std::vector<uint16_t> s(size_t(w) * size_t(h) * size_t(nc));
    const uint32_t top = (1u << precision) - 1u;
    // Slopes with noise, plus the extremes next to each other (the largest differences)
    for (size_t i = 0; i < s.size(); ++i)
        s[i] = uint16_t(i % 11 == 0 ? 0 : i % 11 == 1 ? top : (uint32_t(i) * 37u + rng() % 64u) & top);
    return s;
}

void testRoundTrip()
{
    for (int predictor = 1; predictor <= 7; ++predictor)
        for (int nc = 1; nc <= 4; ++nc)
            for (int precision : {8, 10, 12, 14, 16})
                for (int restart : {0, 1, 7, 23, 46}) { // inside a line, exactly one line, two lines
                    const std::vector<uint16_t> s = picture(23, 9, nc, precision, uint32_t(predictor * 100 + nc));
                    const auto pic = decode(SynthDng::encodeLosslessJpeg(s.data(), 23, 9, nc, precision, predictor, restart));
                    const bool ok = CHECK(pic.has_value()) && CHECK(pic->samples == s)
                        && CHECK(pic->width == 23 && pic->height == 9 && pic->components == nc && pic->precision == precision);
                    if (!ok) {
                        std::printf("  ^ predictor %d, %d components, %d bit, restart %d\n", predictor, nc, precision, restart);
                        return;
                    }
                }
    // A difference of exactly 32768 (category 16, no extra bits)
    const std::vector<uint16_t> jump = {32768, 0, 32768, 65535};
    const auto pic = decode(SynthDng::encodeLosslessJpeg(jump.data(), 4, 1, 1, 16));
    CHECK(pic && pic->samples == jump);
}

void testDamaged()
{
    const std::vector<uint16_t> s = picture(40, 30, 2, 14, 5);
    const QByteArray good = SynthDng::encodeLosslessJpeg(s.data(), 40, 30, 2, 14, 1, 17);
    CHECK(LosslessJpeg::isLossless(bytes(good), size_t(good.size())));
    CHECK(decode(good, s.size()).has_value());
    CHECK(!decode(good, s.size() - 1).has_value()); // the caller's limit

    // Cut anywhere: refused as soon as samples are missing (the last bytes are only padding + end marker)
    for (qsizetype n = 0; n < good.size() - 8; ++n)
        if (!CHECK(!decode(good.left(n)).has_value())) break;

    // Flipped bits: any result, but no crash, and a returned picture is complete
    std::mt19937 rng(7);
    for (int i = 0; i < 20000; ++i) {
        QByteArray bad = good;
        for (int k = 0; k < 1 + i % 4; ++k) {
            const qsizetype at = qsizetype(rng() % uint32_t(i % 2 ? 90 : bad.size())); // every other one: the header
            bad[at] = char(bad[at] ^ (1 << (rng() % 8)));
        }
        const auto pic = decode(bad, 1 << 20);
        if (pic && !CHECK_EQ(pic->samples.size(), size_t(pic->width) * size_t(pic->height) * size_t(pic->components))) break;
    }

    // A tiny stream claiming 65535 x 65535: refused before anything is allocated
    QByteArray huge = good;
    const qsizetype sof = huge.indexOf("\xFF\xC3");
    for (int i = 5; i < 9; ++i) huge[sof + i] = char(0xFF);
    QElapsedTimer t;
    t.start();
    CHECK(!decode(huge, size_t(1) << 40).has_value());
    CHECK(t.elapsed() < 1000);

    // A lossy JPEG belongs to other decoders
    QImage img(16, 16, QImage::Format_RGB888);
    img.fill(Qt::red);
    const QByteArray lossy = SynthDng::detail::encodeJpeg(img, 90);
    CHECK(!LosslessJpeg::isLossless(bytes(lossy), size_t(lossy.size())));
    CHECK(!decode(lossy).has_value());
    CHECK(!LosslessJpeg::isLossless(nullptr, 0));
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QCoreApplication app(argc, argv);
    testRoundTrip();
    testDamaged();
    return Check::result();
}
