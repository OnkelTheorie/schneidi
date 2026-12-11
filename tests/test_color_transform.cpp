// SPDX-License-Identifier: AGPL-3.0-only
// Per-clip input color spaces (core/ColorSpace, engine/ColorTransform):
// - transfer decode(encode(x)) round trips within 1e-5 for every transfer
// - D65 white stays neutral through every primaries matrix
// - Rec.709 on a 709 clip takes the identity fast path
// - HDR (Rec.2020 HLG / PQ and Auto HDR) via ColorTransform == HdrTone output bit for bit
// - Display P3 pure red maps to a sensible in-gamut Rec.709 red (R high, G/B low, no NaN)
// - Apple Log (and S-Log3 / V-Log / LogC3) 18% grey maps to the expected BT.709 mid-grey from the formula
// - 16-bit and 8-bit table paths match the exact reference within 1 code value
#include "check.h"

#include "core/ColorSpace.h"
#include "core/Editor.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/Selection.h"
#include "engine/ColorTransform.h"
#include "engine/HdrTone.h"

#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUndoStack>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <random>
#include <vector>

namespace {

using ColorTransform::Primaries;
using ColorTransform::Transfer;

void testColorSpaceIds()
{
    const auto& all = ColorSpace::allInputs();
    CHECK_EQ(int(all.size()), 14);
    for (const ColorSpace::InputInfo& info : all) {
        const char* id = ColorSpace::id(info.space);
        CHECK(id && id[0] != '\0');
        CHECK_EQ(QByteArray(id), QByteArray(info.id));
        const auto parsed = ColorSpace::fromId(QString::fromLatin1(id));
        CHECK(parsed.has_value() && *parsed == info.space);
        CHECK(ColorSpace::name(info.space) != nullptr);
    }
    CHECK(!ColorSpace::fromId(QStringLiteral("not-a-space")).has_value());
    CHECK(!ColorSpace::fromId(QStringLiteral("")).has_value());
    CHECK(ColorSpace::isHdr(InputColorSpace::Rec2020Hlg));
    CHECK(ColorSpace::isHdr(InputColorSpace::Rec2020Pq));
    CHECK(!ColorSpace::isHdr(InputColorSpace::AppleLog));
    CHECK(ColorSpace::isLog(InputColorSpace::AppleLog));
    CHECK(ColorSpace::isLog(InputColorSpace::SonySLog3));
    CHECK(ColorSpace::isLog(InputColorSpace::PanasonicVLog));
    CHECK(ColorSpace::isLog(InputColorSpace::ArriLogC3));
    CHECK(!ColorSpace::isLog(InputColorSpace::DisplayP3));
    CHECK(!ColorSpace::needsFormatV9(InputColorSpace::Auto));
    CHECK(!ColorSpace::needsFormatV9(InputColorSpace::Unchanged));
    CHECK(ColorSpace::needsFormatV9(InputColorSpace::Rec709));
    CHECK(ColorSpace::needsFormatV9(InputColorSpace::SonySLog3));
}

void testTransferRoundTrips()
{
    struct Case {
        const char* name;
        Transfer transfer;
        double lo, hi;
    };
    const Case cases[] = {
        {"Bt1886", Transfer::Bt1886, 0.0, 1.0},
        {"Srgb", Transfer::Srgb, 0.0, 1.0},
        {"Hlg", Transfer::Hlg, 0.0, 1.0},
        {"Pq", Transfer::Pq, 0.0, 1.0},
        {"AppleLog", Transfer::AppleLog, 0.0, 16.0},
        {"SonySLog3", Transfer::SonySLog3, 0.0, 16.0},
        {"PanasonicVLog", Transfer::PanasonicVLog, 0.0, 16.0},
        {"ArriLogC3", Transfer::ArriLogC3, 0.0, 16.0},
    };
    for (const Case& c : cases) {
        double worst = 0.0;
        for (int i = 0; i <= 200; ++i) {
            const double t = double(i) / 200.0;
            // Cluster samples near black (linear segment) and across highlights
            const double x = c.lo + (c.hi - c.lo) * (t * t * t);
            const double encoded = ColorTransform::encodeTransfer(c.transfer, x);
            const double decoded = ColorTransform::decodeTransfer(c.transfer, encoded);
            CHECK(std::isfinite(encoded) && std::isfinite(decoded));
            const double err = std::abs(decoded - x);
            worst = std::max(worst, err);
        }
        std::printf("transfer round-trip %-14s worst=%.2e\n", c.name, worst);
        CHECK(worst < 1e-5);
    }
}

void testWhitePointNeutral()
{
    const Primaries all[] = {
        Primaries::Rec709,      Primaries::Rec601Ntsc, Primaries::Rec601Pal, Primaries::DisplayP3,
        Primaries::Rec2020,     Primaries::SGamut3Cine, Primaries::VGamut,   Primaries::ArriWideGamut3,
    };
    for (Primaries p : all) {
        const auto m = ColorTransform::toRec709Matrix(p);
        for (int r = 0; r < 3; ++r) {
            const double sum = m[r][0] + m[r][1] + m[r][2];
            CHECK(std::isfinite(sum));
            CHECK(std::abs(sum - 1.0) < 1e-5);
        }
    }
}

void testIdentityFastPath()
{
    CHECK(ColorTransform::isIdentity(InputColorSpace::Auto, HdrTone::Tone{}));
    CHECK(!ColorTransform::isIdentity(InputColorSpace::Auto, HdrTone::Tone{HdrTone::Transfer::Hlg, true}));
    CHECK(ColorTransform::isIdentity(InputColorSpace::Unchanged, HdrTone::Tone{HdrTone::Transfer::Pq, true}));
    CHECK(ColorTransform::isIdentity(InputColorSpace::Rec709, HdrTone::Tone{}));
    CHECK(!ColorTransform::isExplicitTransform(InputColorSpace::Auto));
    CHECK(!ColorTransform::isExplicitTransform(InputColorSpace::Unchanged));
    CHECK(!ColorTransform::isExplicitTransform(InputColorSpace::Rec709));
    CHECK(ColorTransform::isExplicitTransform(InputColorSpace::Srgb));
    CHECK(ColorTransform::isExplicitTransform(InputColorSpace::DisplayP3));
    CHECK(ColorTransform::isExplicitTransform(InputColorSpace::AppleLog));

    const float in[3] = {0.25f, 0.5f, 0.75f};
    float out[3] = {};
    ColorTransform::toRec709(InputColorSpace::Rec709, in, out);
    CHECK(out[0] == in[0] && out[1] == in[1] && out[2] == in[2]);
}

void testHdrBitIdentical()
{
    std::mt19937 rng(42);
    std::uniform_int_distribution<int> dist(0, 65535);
    const int w = 256, h = 16;
    std::vector<uint16_t> in16(size_t(w) * h * 4);
    std::vector<uint8_t> in8(size_t(w) * h * 4);
    for (size_t i = 0; i < size_t(w) * h; ++i) {
        for (int c = 0; c < 4; ++c) {
            in16[i * 4 + c] = uint16_t(dist(rng));
            in8[i * 4 + c] = uint8_t(dist(rng) & 0xff);
        }
    }
    struct Pair {
        InputColorSpace space;
        HdrTone::Tone tone;
    };
    const Pair pairs[] = {
        {InputColorSpace::Rec2020Hlg, {HdrTone::Transfer::Hlg, true}},
        {InputColorSpace::Rec2020Pq, {HdrTone::Transfer::Pq, true}},
    };
    for (const Pair& p : pairs) {
        std::vector<uint8_t> a(size_t(w) * h * 4), b(size_t(w) * h * 4);
        HdrTone::toSdrRgba64(p.tone, in16.data(), w * 8, a.data(), w * 4, w, h, 1);
        ColorTransform::toRec709Rgba64(p.space, in16.data(), w * 8, b.data(), w * 4, w, h, 1);
        CHECK_EQ(std::memcmp(a.data(), b.data(), a.size()), 0);

        // Auto with streamTone also bit-identical
        std::vector<uint8_t> c(size_t(w) * h * 4);
        ColorTransform::toRec709Rgba64(InputColorSpace::Auto, in16.data(), w * 8, c.data(), w * 4, w, h, 1, p.tone);
        CHECK_EQ(std::memcmp(a.data(), c.data(), a.size()), 0);

        // 8-bit in-place path too
        std::vector<uint8_t> a8 = in8, b8 = in8;
        HdrTone::toSdrRgba8(p.tone, a8.data(), w, h, 1, false);
        ColorTransform::toRec709Rgba8(p.space, b8.data(), w, h, 1, false);
        CHECK_EQ(std::memcmp(a8.data(), b8.data(), a8.size()), 0);
    }
}

void testDisplayP3Red()
{
    const float red[3] = {1.0f, 0.0f, 0.0f};
    float out[3] = {};
    ColorTransform::toRec709(InputColorSpace::DisplayP3, red, out);
    std::printf("Display P3 red -> Rec.709: %.4f %.4f %.4f\n", out[0], out[1], out[2]);
    for (float v : out) CHECK(std::isfinite(v) && v >= 0.0f && v <= 1.0f);
    CHECK(out[0] > 0.95f);
    CHECK(out[1] < 0.30f && out[2] < 0.35f);
    CHECK(out[0] > out[1] + 0.6f && out[0] > out[2] + 0.6f);
}

void testCameraLogMidGrey()
{
    // Expected Rec.709 code value for 18% linear scene reflectance through the HdrTone shoulder + BT.1886 encode:
    //   linear = 0.18 -> * kGain(0.6) = 0.108 (<= kKnee 0.45, linear region) -> 0.108^(1/2.4) = 0.39583...
    // (Compare standard BT.709 OETF of 0.18 = 0.409.)
    const double expected = std::pow(0.18 * HdrTone::kGain, 1.0 / HdrTone::kDisplayGamma);

    // Apple Log 18% grey code value: 0.08550479 * log2(0.18 + 0.00964052) + 0.69336945 = 0.48827...
    const float appleGrey = float(ColorTransform::encodeTransfer(Transfer::AppleLog, 0.18));
    CHECK(std::abs(appleGrey - 0.48827f) < 1e-4f);

    struct LogCase {
        const char* name;
        InputColorSpace space;
        Transfer transfer;
    };
    const LogCase logs[] = {
        {"AppleLog", InputColorSpace::AppleLog, Transfer::AppleLog},
        {"SonySLog3", InputColorSpace::SonySLog3, Transfer::SonySLog3},
        {"PanasonicVLog", InputColorSpace::PanasonicVLog, Transfer::PanasonicVLog},
        {"ArriLogC3", InputColorSpace::ArriLogC3, Transfer::ArriLogC3},
    };
    for (const LogCase& c : logs) {
        const float code = float(ColorTransform::encodeTransfer(c.transfer, 0.18));
        const float in[3] = {code, code, code};
        float out[3] = {};
        ColorTransform::toRec709(c.space, in, out);
        std::printf("%-14s 18%% code=%.5f -> Rec.709=%.5f (expected %.5f)\n", c.name, code, out[1], expected);
        CHECK(std::abs(out[0] - expected) < 1e-3);
        CHECK(std::abs(out[1] - expected) < 1e-3);
        CHECK(std::abs(out[2] - expected) < 1e-3);
        CHECK(std::abs(out[0] - out[1]) < 1e-4 && std::abs(out[2] - out[1]) < 1e-4);
    }
}

void testTablesAgainstExact()
{
    std::mt19937 rng(123);
    std::uniform_int_distribution<int> d16(0, 65535);
    const InputColorSpace spaces[] = {
        InputColorSpace::Srgb,         InputColorSpace::Rec601Ntsc, InputColorSpace::Rec601Pal,
        InputColorSpace::DisplayP3,    InputColorSpace::Rec2020Sdr, InputColorSpace::AppleLog,
        InputColorSpace::SonySLog3,    InputColorSpace::PanasonicVLog, InputColorSpace::ArriLogC3,
    };
    const int n = 1024;
    std::vector<uint16_t> in16(size_t(n) * 4);
    std::vector<uint8_t> in8(size_t(n) * 4);
    for (int i = 0; i < n; ++i) {
        for (int c = 0; c < 3; ++c) {
            const uint16_t v = uint16_t(i < 256 ? i * 257 : d16(rng));
            in16[size_t(i) * 4 + c] = v;
            in8[size_t(i) * 4 + c] = uint8_t(v >> 8);
        }
        if (i < 256) {
            in16[size_t(i) * 4 + 1] = in16[size_t(i) * 4 + 2] = in16[size_t(i) * 4];
            in8[size_t(i) * 4 + 1] = in8[size_t(i) * 4 + 2] = in8[size_t(i) * 4];
        }
        in16[size_t(i) * 4 + 3] = 50000;
        in8[size_t(i) * 4 + 3] = 200;
    }
    for (InputColorSpace s : spaces) {
        std::vector<uint8_t> out16(size_t(n) * 4);
        ColorTransform::toRec709Rgba64(s, in16.data(), n * 8, out16.data(), n * 4, n, 1);
        int worst16 = 0;
        for (int i = 0; i < n; ++i) {
            const float in[3] = {in16[size_t(i) * 4] / 65535.0f, in16[size_t(i) * 4 + 1] / 65535.0f,
                                 in16[size_t(i) * 4 + 2] / 65535.0f};
            float ref[3];
            ColorTransform::toRec709(s, in, ref);
            for (int c = 0; c < 3; ++c)
                worst16 = std::max(worst16, std::abs(int(out16[size_t(i) * 4 + c]) - int(std::lround(ref[c] * 255))));
            CHECK_EQ(int(out16[size_t(i) * 4 + 3]), int((50000 + 128) / 257));
        }
        CHECK(worst16 <= 1);

        // 8-bit in-place (both RGBA and BGRA)
        std::vector<uint8_t> out8 = in8;
        ColorTransform::toRec709Rgba8(s, out8.data(), n, 1, 1, false);
        int worst8 = 0;
        for (int i = 0; i < n; ++i) {
            const float in[3] = {in8[size_t(i) * 4] / 255.0f, in8[size_t(i) * 4 + 1] / 255.0f,
                                 in8[size_t(i) * 4 + 2] / 255.0f};
            float ref[3];
            ColorTransform::toRec709(s, in, ref);
            for (int c = 0; c < 3; ++c)
                worst8 = std::max(worst8, std::abs(int(out8[size_t(i) * 4 + c]) - int(std::lround(ref[c] * 255))));
            CHECK_EQ(int(out8[size_t(i) * 4 + 3]), 200);
        }
        CHECK(worst8 <= 1);

        std::vector<uint8_t> bgra = in8;
        for (int i = 0; i < n; ++i) std::swap(bgra[size_t(i) * 4], bgra[size_t(i) * 4 + 2]);
        ColorTransform::toRec709Rgba8(s, bgra.data(), n, 1, 1, true);
        for (int i = 0; i < n; ++i) {
            CHECK_EQ(int(bgra[size_t(i) * 4]), int(out8[size_t(i) * 4 + 2]));
            CHECK_EQ(int(bgra[size_t(i) * 4 + 1]), int(out8[size_t(i) * 4 + 1]));
            CHECK_EQ(int(bgra[size_t(i) * 4 + 2]), int(out8[size_t(i) * 4]));
            CHECK_EQ(int(bgra[size_t(i) * 4 + 3]), 200);
        }
    }
}

void testProjectFileRoundTrip()
{
    auto versionOf = [](const QByteArray& json) {
        return QJsonDocument::fromJson(json).object().value("version").toInt();
    };
    ProjectData d;
    d.timeline.video.resize(1);
    Clip c;
    c.id = 1;
    c.kind = ClipKind::Media;
    c.mediaPath = "/fixtures/media/a.mov";
    c.out = 25;
    d.timeline.video[0].clips << c;

    // Auto keeps old version (4) and omits both inputColorSpace and hdrToSdr
    const QByteArray autoJson = ProjectFile::toJson(d, "/fixtures/p.schneidi");
    CHECK_EQ(versionOf(autoJson), 4);
    CHECK(!ProjectFile::clipJson(c).contains("inputColorSpace"));
    CHECK(!ProjectFile::clipJson(c).contains("hdrToSdr"));

    // Unchanged keeps old version (4) and writes both inputColorSpace:"unchanged" and hdrToSdr:false for 0.28
    d.timeline.video[0].clips[0].inputColorSpace = InputColorSpace::Unchanged;
    const QByteArray unchJson = ProjectFile::toJson(d, "/fixtures/p.schneidi");
    CHECK_EQ(versionOf(unchJson), 4);
    const QJsonObject unchClip = ProjectFile::clipJson(d.timeline.video[0].clips[0]);
    CHECK_EQ(unchClip.value("inputColorSpace").toString(), QStringLiteral("unchanged"));
    CHECK(unchClip.value("hdrToSdr") == false);

    // Legacy 0.28 file with only "hdrToSdr": false loads as Unchanged
    const QByteArray legacy = R"({
        "app": "schneidi", "version": 4, "fps": 25,
        "format": {"width": 1920, "height": 1080, "fpsNum": 25, "fpsDen": 1},
        "media": [{"path": "/fixtures/media/a.mov", "name": "a.mov", "length": 100, "hasVideo": true, "hasAudio": false}],
        "timeline": {
            "video": [{"name": "V1", "clips": [{"id": 1, "media": 0, "start": 0, "in": 0, "out": 25, "hdrToSdr": false}]}],
            "audio": []
        }
    })";
    ProjectData back;
    QString err;
    if (CHECK(ProjectFile::fromJson(legacy, "/fixtures/p.schneidi", &back, &err)))
        CHECK(back.timeline.video[0].clips[0].inputColorSpace == InputColorSpace::Unchanged);

    // Explicit space (e.g. Sony S-Log3) bumps format version to 9 and round-trips cleanly
    d.timeline.video[0].clips[0].inputColorSpace = InputColorSpace::SonySLog3;
    const QByteArray logJson = ProjectFile::toJson(d, "/fixtures/p.schneidi");
    CHECK_EQ(versionOf(logJson), 9);
    const QJsonObject logClip = ProjectFile::clipJson(d.timeline.video[0].clips[0]);
    CHECK_EQ(logClip.value("inputColorSpace").toString(), QStringLiteral("sony-slog3"));
    CHECK(!logClip.contains("hdrToSdr"));
    ProjectData backLog;
    if (CHECK(ProjectFile::fromJson(logJson, "/fixtures/p.schneidi", &backLog, &err)))
        CHECK(backLog.timeline.video[0].clips[0].inputColorSpace == InputColorSpace::SonySLog3);

    // Explicit space inside a non-current sequence also bumps version to 9
    ProjectData seqData;
    seqData.timeline.video.resize(1);
    Sequence seq;
    seq.id = 2;
    seq.name = "Nested";
    seq.timeline.video.resize(1);
    Clip nested = c;
    nested.inputColorSpace = InputColorSpace::AppleLog;
    seq.timeline.video[0].clips << nested;
    seqData.sequences << seq;
    seqData.currentSequence = 1;
    CHECK_EQ(versionOf(ProjectFile::toJson(seqData, "/fixtures/p.schneidi")), 9);

    // Unknown inputColorSpace falls back cleanly to Auto
    const QByteArray unknown = R"({
        "app": "schneidi", "version": 9, "fps": 25,
        "format": {"width": 1920, "height": 1080, "fpsNum": 25, "fpsDen": 1},
        "media": [{"path": "/fixtures/media/a.mov", "name": "a.mov", "length": 100, "hasVideo": true, "hasAudio": false}],
        "timeline": {
            "video": [{"name": "V1", "clips": [{"id": 1, "media": 0, "start": 0, "in": 0, "out": 25, "inputColorSpace": "zzz-future"}]}],
            "audio": []
        }
    })";
    ProjectData backUnknown;
    if (CHECK(ProjectFile::fromJson(unknown, "/fixtures/p.schneidi", &backUnknown, &err)))
        CHECK(backUnknown.timeline.video[0].clips[0].inputColorSpace == InputColorSpace::Auto);
}

void testEditorUndo()
{
    Project p;
    Selection sel;
    Editor ed(&p, &sel);
    p.edit("setup", [](Timeline& tl) {
        tl.video.resize(1);
        tl.audio.resize(1);
        Clip v;
        v.id = 1;
        v.mediaPath = "/fixtures/media/a.mov";
        v.out = 24;
        tl.video[0].clips << v;
        Clip a = v;
        a.id = 2;
        tl.audio[0].clips << a;
    });
    const int before = p.undoStack()->index();
    CHECK_EQ(ed.setInputColorSpace({1, 2}, InputColorSpace::AppleLog), 1);
    CHECK_EQ(p.undoStack()->index(), before + 1);
    CHECK(p.timeline().video[0].clips[0].inputColorSpace == InputColorSpace::AppleLog);
    CHECK(p.timeline().audio[0].clips[0].inputColorSpace == InputColorSpace::Auto);
    CHECK_EQ(ed.setInputColorSpace({1}, InputColorSpace::AppleLog), 0); // unchanged
    CHECK_EQ(p.undoStack()->index(), before + 1);
    p.undoStack()->undo();
    CHECK(p.timeline().video[0].clips[0].inputColorSpace == InputColorSpace::Auto);
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QCoreApplication app(argc, argv);
    Check::initApp("color_transform");
    testColorSpaceIds();
    testTransferRoundTrips();
    testWhitePointNeutral();
    testIdentityFastPath();
    testHdrBitIdentical();
    testDisplayP3Red();
    testCameraLogMidGrey();
    testTablesAgainstExact();
    testProjectFileRoundTrip();
    testEditorUndo();
    return Check::result();
}
