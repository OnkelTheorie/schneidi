// SPDX-License-Identifier: AGPL-3.0-only
// Color matrix effect ("color_matrix", Farbmatrix): 3x3 matrix (-4..4, default identity) + RGB offset (-1..1, default 0)
// in linear light (BT.1886 decode -> matrix + offset -> clamp -> BT.1886 encode), alpha unchanged.
// Tests: registry/i18n, identity bit-identical, channel swap, known matrix vs exact formula within 1 code value,
// offset & clamping, parallel rows on large frame, keyframes in the middle via Renderer, undo & project round trip
// (format version <= 9, unknown effect safety), CLI (`effects`, `help`, `edit`, `keyframe`, `info`).
#include "render_check.h"

#include "cli/Commands.h"
#include "core/Editor.h"
#include "core/EffectRegistry.h"
#include "core/I18n.h"
#include "core/Keyframes.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/ProjectFormat.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"
#include "engine/VideoEffects.h"

#include <QApplication>
#include <QColor>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QUndoStack>

#include <algorithm>
#include <clocale>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

constexpr double kGamma = 2.4;

int exactChannel(double linear)
{
    const double c = std::clamp(linear, 0.0, 1.0);
    return int(std::lround(std::pow(c, 1.0 / kGamma) * 255.0));
}

void exactPixel(const uint8_t in[4], const VideoEffects::ColorMatrixParams& p, uint8_t out[4])
{
    const double r = std::pow(in[0] / 255.0, kGamma);
    const double g = std::pow(in[1] / 255.0, kGamma);
    const double b = std::pow(in[2] / 255.0, kGamma);
    for (int i = 0; i < 3; ++i) {
        const double v = p.m[i][0] * r + p.m[i][1] * g + p.m[i][2] * b + p.offset[i];
        out[i] = uint8_t(exactChannel(v));
    }
    out[3] = in[3];
}

// Synthetic RGBA image covering gradients, extremes, saturated hues and varying alpha
std::vector<uint8_t> makeTestRgba(int w, int h)
{
    std::vector<uint8_t> px(size_t(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            uint8_t* p = px.data() + (size_t(y) * w + x) * 4;
            p[0] = uint8_t((x * 255) / std::max(1, w - 1));
            p[1] = uint8_t((y * 255) / std::max(1, h - 1));
            p[2] = uint8_t(((x * 7 + y * 13) & 0xff));
            p[3] = uint8_t(((x + y * 3) * 17) & 0xff);
        }
    }
    // Include pure black, pure white, primaries and mid-gray with distinct alphas
    const uint8_t specials[][4] = {
        {0, 0, 0, 0},       {0, 0, 0, 180},     {255, 255, 255, 255}, {255, 0, 0, 200},
        {0, 255, 0, 128},   {0, 0, 255, 64},    {128, 128, 128, 255}, {240, 240, 240, 42},
        {1, 2, 3, 99},      {254, 253, 252, 1}, {180, 90, 45, 255},   {32, 192, 110, 211},
    };
    for (size_t i = 0; i < std::size(specials) && i < size_t(w) * h; ++i)
        std::memcpy(px.data() + i * 4, specials[i], 4);
    return px;
}

QJsonObject runCli(const QString& name, const QJsonObject& raw)
{
    const Cli::Command* cmd = Cli::find(name);
    if (!cmd) return {{"error", "no command " + name}};
    Cli::Context ctx;
    try {
        return cmd->run(Cli::normalize(*cmd, raw), ctx);
    } catch (const Cli::Error& e) {
        qWarning().noquote() << "unexpected CLI error" << e.code << e.message;
        return {{"error", e.code + ": " + e.message}};
    }
}

QJsonObject findObject(const QJsonValue& v, const QString& key, const QString& value)
{
    if (v.isObject()) {
        const QJsonObject o = v.toObject();
        if (o.value(key).toString() == value) return o;
        for (const QJsonValue& x : o)
            if (QJsonObject r = findObject(x, key, value); !r.isEmpty()) return r;
    } else if (v.isArray()) {
        for (const QJsonValue& x : v.toArray())
            if (QJsonObject r = findObject(x, key, value); !r.isEmpty()) return r;
    }
    return {};
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("color_matrix");
    Check::initEngine();
    std::setlocale(LC_NUMERIC, "C");

    // ---- 1. Registry, parameters, and i18n ----
    {
        I18n::install("de");
        const EffectDescriptor* d = EffectRegistry::find("color_matrix");
        if (!CHECK(d != nullptr)) return Check::result();
        CHECK_EQ(d->name, QString("Farbmatrix"));
        CHECK(d->video);
        CHECK(d->library);
        CHECK(!d->fixed);
        CHECK(d->category == EffectCategory::Color);
        CHECK(VideoEffects::isOwn("color_matrix"));
        CHECK_EQ(d->params.size(), 12);

        const struct {
            const char* key;
            double def, min, max;
        } expected[] = {
            {"rr", 1.0, -4.0, 4.0},      {"rg", 0.0, -4.0, 4.0},      {"rb", 0.0, -4.0, 4.0},
            {"gr", 0.0, -4.0, 4.0},      {"gg", 1.0, -4.0, 4.0},      {"gb", 0.0, -4.0, 4.0},
            {"br", 0.0, -4.0, 4.0},      {"bg", 0.0, -4.0, 4.0},      {"bb", 1.0, -4.0, 4.0},
            {"offset_r", 0.0, -1.0, 1.0}, {"offset_g", 0.0, -1.0, 1.0}, {"offset_b", 0.0, -1.0, 1.0},
        };
        for (const auto& e : expected) {
            const EffectParam* p = EffectRegistry::findParam(*d, QString::fromLatin1(e.key));
            if (!CHECK(p != nullptr)) continue;
            CHECK(p->type == EffectParam::Double);
            CHECK_EQ(p->mltProperty, QString::fromLatin1(e.key));
            CHECK_EQ(p->defaultValue.toDouble(), e.def);
            CHECK_EQ(p->min, e.min);
            CHECK_EQ(p->max, e.max);
            CHECK(p->anim == Keys::effectParam("color_matrix", QString::fromLatin1(e.key)));
        }

        I18n::install("en");
        const EffectDescriptor* den = EffectRegistry::find("color_matrix");
        CHECK(den && den->name == QString("Color matrix"));
        I18n::install("de");
    }

    // ---- 2. Identity: bit-identical to no effect ----
    {
        const int w = 64, h = 64;
        const std::vector<uint8_t> src = makeTestRgba(w, h);
        std::vector<uint8_t> dst = src;
        VideoEffects::ColorMatrixParams id;
        VideoEffects::colorMatrix(dst.data(), w, h, id);
        CHECK(dst == src);

        // Also via VideoEffects::apply with empty params (defaults)
        std::vector<uint8_t> viaApply = src;
        VideoEffects::Params empty;
        CHECK(VideoEffects::apply("color_matrix", viaApply.data(), w, h, empty, 0));
        CHECK(viaApply == src);
    }

    // ---- 3. Channel swap (R <-> B and cyclic R<-G<-B<-R), alpha unchanged ----
    {
        const int w = 64, h = 64;
        const std::vector<uint8_t> src = makeTestRgba(w, h);

        // R <-> B swap
        VideoEffects::ColorMatrixParams swapRB;
        swapRB.m[0][0] = 0; swapRB.m[0][2] = 1;
        swapRB.m[2][0] = 1; swapRB.m[2][2] = 0;
        std::vector<uint8_t> dst = src;
        VideoEffects::colorMatrix(dst.data(), w, h, swapRB);
        int maxErr = 0;
        bool alphaExact = true;
        for (size_t i = 0; i < size_t(w) * h; ++i) {
            const uint8_t* s = src.data() + i * 4;
            const uint8_t* o = dst.data() + i * 4;
            maxErr = std::max({maxErr, std::abs(int(o[0]) - int(s[2])), std::abs(int(o[1]) - int(s[1])),
                               std::abs(int(o[2]) - int(s[0]))});
            alphaExact &= (o[3] == s[3]);
        }
        CHECK_EQ(maxErr, 0);
        CHECK(alphaExact);

        // Cyclic shift: R_out = G_in, G_out = B_in, B_out = R_in
        VideoEffects::ColorMatrixParams cyc;
        cyc.m[0][0] = 0; cyc.m[0][1] = 1; cyc.m[0][2] = 0;
        cyc.m[1][0] = 0; cyc.m[1][1] = 0; cyc.m[1][2] = 1;
        cyc.m[2][0] = 1; cyc.m[2][1] = 0; cyc.m[2][2] = 0;
        std::vector<uint8_t> dst2 = src;
        VideoEffects::colorMatrix(dst2.data(), w, h, cyc);
        int maxErr2 = 0;
        bool alphaExact2 = true;
        for (size_t i = 0; i < size_t(w) * h; ++i) {
            const uint8_t* s = src.data() + i * 4;
            const uint8_t* o = dst2.data() + i * 4;
            maxErr2 = std::max({maxErr2, std::abs(int(o[0]) - int(s[1])), std::abs(int(o[1]) - int(s[2])),
                                std::abs(int(o[2]) - int(s[0]))});
            alphaExact2 &= (o[3] == s[3]);
        }
        CHECK_EQ(maxErr2, 0);
        CHECK(alphaExact2);
    }

    // ---- 4. Known matrix against exact BT.1886 formula within 1 code value (and large frame for parallel rows) ----
    {
        // 512x256 = 131072 pixels (> 65536) exercises multi-threaded Compose::forRows
        const int w = 512, h = 256;
        const std::vector<uint8_t> src = makeTestRgba(w, h);
        VideoEffects::ColorMatrixParams p;
        p.m[0][0] = 1.25;  p.m[0][1] = -0.15; p.m[0][2] = 0.05;
        p.m[1][0] = -0.10; p.m[1][1] = 0.90;  p.m[1][2] = 0.20;
        p.m[2][0] = 0.05;  p.m[2][1] = -0.25; p.m[2][2] = 1.35;
        std::vector<uint8_t> dst = src;
        VideoEffects::colorMatrix(dst.data(), w, h, p);

        int maxErr = 0;
        bool alphaExact = true;
        for (size_t i = 0; i < size_t(w) * h; ++i) {
            uint8_t exp[4];
            exactPixel(src.data() + i * 4, p, exp);
            const uint8_t* o = dst.data() + i * 4;
            for (int c = 0; c < 3; ++c) maxErr = std::max(maxErr, std::abs(int(o[c]) - int(exp[c])));
            alphaExact &= (o[3] == exp[3]);
        }
        CHECK(maxErr <= 1);
        CHECK(alphaExact);
    }

    // ---- 5. Offset (positive, negative, clamping to 0..255, alpha unchanged) ----
    {
        const int w = 32, h = 32;
        const std::vector<uint8_t> src = makeTestRgba(w, h);
        VideoEffects::ColorMatrixParams p;
        p.offset[0] = 0.25;
        p.offset[1] = 0.0;
        p.offset[2] = -0.15;
        std::vector<uint8_t> dst = src;
        VideoEffects::colorMatrix(dst.data(), w, h, p);

        int maxErr = 0;
        bool alphaExact = true;
        for (size_t i = 0; i < size_t(w) * h; ++i) {
            uint8_t exp[4];
            exactPixel(src.data() + i * 4, p, exp);
            const uint8_t* o = dst.data() + i * 4;
            for (int c = 0; c < 3; ++c) maxErr = std::max(maxErr, std::abs(int(o[c]) - int(exp[c])));
            alphaExact &= (o[3] == exp[3]);
        }
        CHECK(maxErr <= 1);
        CHECK(alphaExact);

        // Specifically check special pixel 1: black (0, 0, 0, 180) -> R = round(0.25^(1/2.4)*255) = 143, G = 0, B = 0, A = 180
        const uint8_t* blk = dst.data() + 1 * 4;
        CHECK(std::abs(int(blk[0]) - exactChannel(0.25)) <= 1);
        CHECK_EQ(int(blk[1]), 0);
        CHECK_EQ(int(blk[2]), 0);
        CHECK_EQ(int(blk[3]), 180);

        // Special pixel 7: near-white (240, 240, 240, 42) -> R clamps to 255, alpha stays 42
        const uint8_t* hi = dst.data() + 7 * 4;
        CHECK_EQ(int(hi[0]), 255);
        CHECK_EQ(int(hi[3]), 42);
    }

    // ---- 6. Renderer: identity bit-identical, channel swap, keyframe in the middle ----
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    const QString stillPath = tmp.filePath("solid.png");
    const uint8_t kSrcRgb[4] = {200, 120, 60, 255};
    {
        QImage img(64, 36, QImage::Format_RGBA8888);
        img.fill(QColor(kSrcRgb[0], kSrcRgb[1], kSrcRgb[2], kSrcRgb[3]));
        CHECK(img.save(stillPath));
    }
    ProjectFormat fmt;
    fmt.width = 64;
    fmt.height = 36;
    fmt.rate = FrameRate{25, 1};

    auto makeTimeline = [&](const std::function<void(Clip&)>& fn) {
        Timeline tl;
        tl.video.resize(1);
        Clip c;
        c.id = 1;
        c.mediaPath = stillPath;
        c.in = 0;
        c.out = 29;
        fn(c);
        tl.video[0].clips << c;
        return tl;
    };

    {
        const QImage ref = Check::renderFrame(makeTimeline([](Clip&) {}), fmt, 0);
        const QImage idImg = Check::renderFrame(makeTimeline([](Clip& c) { EffectRegistry::add(c, "color_matrix"); }), fmt, 0);
        CHECK(!ref.isNull() && !idImg.isNull());
        CHECK(idImg == ref); // bit-identical to no effect

        // Keyframes: frame 0 -> identity (rr=1, rg=0, offset_b=0), frame 20 -> rr=0, rg=1, offset_b=0.5
        // Middle frame 10 -> rr=0.5, rg=0.5, offset_b=0.25
        const Timeline keyed = makeTimeline([](Clip& c) {
            EffectRegistry::add(c, "color_matrix");
            Keys::setKey(c, Keys::effectParam("color_matrix", "rr"), 0, 1.0);
            Keys::setKey(c, Keys::effectParam("color_matrix", "rr"), 20, 0.0);
            Keys::setKey(c, Keys::effectParam("color_matrix", "rg"), 0, 0.0);
            Keys::setKey(c, Keys::effectParam("color_matrix", "rg"), 20, 1.0);
            Keys::setKey(c, Keys::effectParam("color_matrix", "offset_b"), 0, 0.0);
            Keys::setKey(c, Keys::effectParam("color_matrix", "offset_b"), 20, 0.5);
        });

        const QImage f0 = Check::renderFrame(keyed, fmt, 0);
        const QImage f10 = Check::renderFrame(keyed, fmt, 10);
        const QImage f20 = Check::renderFrame(keyed, fmt, 20);
        CHECK(f0 == ref); // at frame 0 it is identity -> bit-identical

        VideoEffects::ColorMatrixParams midP;
        midP.m[0][0] = 0.5;
        midP.m[0][1] = 0.5;
        midP.offset[2] = 0.25;
        uint8_t expMid[4];
        exactPixel(kSrcRgb, midP, expMid);
        const QColor cMid = f10.pixelColor(32, 18);
        CHECK(std::abs(cMid.red() - int(expMid[0])) <= 1);
        CHECK(std::abs(cMid.green() - int(expMid[1])) <= 1);
        CHECK(std::abs(cMid.blue() - int(expMid[2])) <= 1);

        VideoEffects::ColorMatrixParams endP;
        endP.m[0][0] = 0.0;
        endP.m[0][1] = 1.0;
        endP.offset[2] = 0.5;
        uint8_t expEnd[4];
        exactPixel(kSrcRgb, endP, expEnd);
        const QColor cEnd = f20.pixelColor(32, 18);
        CHECK(std::abs(cEnd.red() - int(expEnd[0])) <= 1);
        CHECK(std::abs(cEnd.green() - int(expEnd[1])) <= 1);
        CHECK(std::abs(cEnd.blue() - int(expEnd[2])) <= 1);
    }

    // ---- 7. Undo and project file round trip (format version <= 9, unknown effect stays safe) ----
    {
        Project project;
        Selection sel;
        Editor editor(&project, &sel);
        project.addMedia(MediaInfo{stillPath, "solid.png", 30, true, false, true});
        Timeline tl;
        tl.video.resize(1);
        Clip c;
        c.id = project.newClipId();
        c.mediaPath = stillPath;
        c.out = 29;
        tl.video[0].clips << c;
        project.load(ProjectData{fmt, 0, project.media(), {}, tl, c.id, 0});
        const int vid = c.id;

        editor.addEffect({vid}, "color_matrix");
        const Clip* added = TimelineOps::findClip(project.timeline(), vid);
        CHECK(added && EffectRegistry::has(*added, "color_matrix"));
        project.undoStack()->undo();
        CHECK(!EffectRegistry::has(*TimelineOps::findClip(project.timeline(), vid), "color_matrix"));
        project.undoStack()->redo();
        CHECK(EffectRegistry::has(*TimelineOps::findClip(project.timeline(), vid), "color_matrix"));

        editor.modifyClips({vid}, "Matrix", [](Clip& x) {
            EffectInstance* inst = EffectRegistry::instance(x, "color_matrix");
            inst->params["rr"] = 0.0;
            inst->params["rb"] = 1.0;
            inst->params["offset_g"] = -0.125;
            Keys::setKey(x, Keys::effectParam("color_matrix", "rr"), 0, 1.0);
            Keys::setKey(x, Keys::effectParam("color_matrix", "rr"), 10, 0.25);
        });

        const QString projPath = tmp.filePath("matrix.schneidi");
        QString err;
        const QByteArray savedJson = ProjectFile::toJson(project.data(), projPath);
        const QJsonObject root = QJsonDocument::fromJson(savedJson).object();
        CHECK(root.value("version").toInt() <= 9); // do not raise format version beyond 9
        CHECK(ProjectFile::save(project.data(), projPath, &err));

        ProjectData loaded;
        CHECK(ProjectFile::load(projPath, &loaded, &err));
        const Clip* lc = TimelineOps::findClip(loaded.timeline, vid);
        const Clip* orig = TimelineOps::findClip(project.timeline(), vid);
        CHECK(lc && orig);
        if (lc && orig) {
            CHECK(lc->effects == orig->effects);
            CHECK(lc->keys == orig->keys);
            CHECK_EQ(EffectRegistry::value(*lc, "color_matrix", "rb").toDouble(), 1.0);
            CHECK_EQ(EffectRegistry::value(*lc, "color_matrix", "offset_g").toDouble(), -0.125);
            CHECK(std::abs(Keys::valueAt(*lc, Keys::effectParam("color_matrix", "rr"), 5) - 0.625) < 1e-9);
        }

        // An unknown effect id in a project file loads cleanly without breaking or losing its parameters/keyframes
        QByteArray unknownJson = savedJson;
        unknownJson.replace("\"color_matrix\"", "\"future_color_matrix_v2\"");
        unknownJson.replace("\"fx:color_matrix:", "\"fx:future_color_matrix_v2:");
        ProjectData unk;
        CHECK(ProjectFile::fromJson(unknownJson, projPath, &unk, &err));
        const Clip* uc = TimelineOps::findClip(unk.timeline, vid);
        CHECK(uc && EffectRegistry::has(*uc, "future_color_matrix_v2"));
        if (uc) {
            CHECK_EQ(EffectRegistry::instance(*uc, "future_color_matrix_v2")->params.value("rb").toDouble(), 1.0);
            CHECK(Keys::animated(*uc, Keys::effectParam("future_color_matrix_v2", "rr")));
        }
    }

    // ---- 8. CLI (`effects`, `help`, `edit` op `effect` + `keyframe`, `info`) ----
    {
        // `effects` list & category filter & single effect detail
        const QJsonObject allFx = runCli("effects", {});
        CHECK(!allFx.contains("error"));
        CHECK(!findObject(allFx.value("effects"), "effect", "color_matrix").isEmpty());

        const QJsonObject colorFx = runCli("effects", {{"category", "color"}});
        CHECK(!colorFx.contains("error"));
        CHECK(!findObject(colorFx.value("effects"), "effect", "color_matrix").isEmpty());

        const QJsonObject detail = runCli("effects", {{"effect", "color_matrix"}});
        CHECK(!detail.contains("error"));
        const QJsonObject fxObj = findObject(detail.value("effects"), "effect", "color_matrix");
        CHECK(!fxObj.isEmpty());
        CHECK_EQ(fxObj.value("params").toArray().size(), 12);
        CHECK(!fxObj.value("note").toString().isEmpty());

        // `help edit op:effect` mentions color_matrix
        const QJsonObject helpFx = runCli("help", {{"command", "edit"}, {"op", "effect"}});
        CHECK(!helpFx.contains("error"));
        const QJsonObject opObj = helpFx["commands"].toArray()[0].toObject()["ops"].toArray()[0].toObject();
        CHECK(opObj.value("details").toString().contains("color_matrix"));

        // `new`, `append`, `edit` effect + keyframe, `info`
        const QString cliProj = tmp.filePath("cli.schneidi");
        CHECK(!runCli("new", {{"project", cliProj}, {"width", 64}, {"height", 36}, {"fps", 25},
                              {"media", QJsonArray{stillPath}}}).contains("error"));
        CHECK(!runCli("edit", {{"project", cliProj},
                               {"ops", QJsonArray{QJsonObject{{"op", "append"}, {"media", stillPath}, {"duration", "1s"}}}}}).contains("error"));

        ProjectData d;
        CHECK(ProjectFile::load(cliProj, &d, nullptr));
        const int clipId = d.timeline.video[0].clips.first().id;

        const QJsonObject editRes = runCli(
            "edit",
            {{"project", cliProj},
             {"ops",
              QJsonArray{
                  QJsonObject{{"op", "effect"},
                              {"clips", QJsonArray{clipId}},
                              {"effect", "color_matrix"},
                              {"params", QJsonObject{{"rr", 0.0}, {"rb", 1.0}, {"br", 1.0}, {"bb", 0.0}, {"offset_r", 0.1}}}},
                  QJsonObject{{"op", "keyframe"},
                              {"clips", QJsonArray{clipId}},
                              {"param", "color_matrix.offset_g"},
                              {"at", 0},
                              {"value", 0.0}},
                  QJsonObject{{"op", "keyframe"},
                              {"clips", QJsonArray{clipId}},
                              {"param", "color_matrix.offset_g"},
                              {"at", 20},
                              {"value", 0.5}},
              }}});
        CHECK(!editRes.contains("error"));

        const QJsonObject info = runCli("info", {{"project", cliProj}});
        CHECK(!info.contains("error"));
        const QJsonObject infoFx = findObject(info, "effect", "color_matrix");
        CHECK(!infoFx.isEmpty());
        CHECK_EQ(infoFx.value("params").toObject().value("rb").toDouble(), 1.0);
        CHECK_EQ(infoFx.value("params").toObject().value("offset_r").toDouble(), 0.1);
        CHECK(QJsonDocument(info).toJson().contains("color_matrix.offset_g"));

        // Verify saved clip actually renders with the CLI-applied matrix + keyframe
        ProjectData after;
        CHECK(ProjectFile::load(cliProj, &after, nullptr));
        const QImage rendered = Check::renderFrame(after.timeline, after.format, 10);
        VideoEffects::ColorMatrixParams cliP;
        cliP.m[0][0] = 0.0; cliP.m[0][2] = 1.0;
        cliP.m[2][0] = 1.0; cliP.m[2][2] = 0.0;
        cliP.offset[0] = 0.1;
        cliP.offset[1] = 0.25; // midpoint of 0.0 -> 0.5 at frame 10 of 0..20
        uint8_t expCli[4];
        exactPixel(kSrcRgb, cliP, expCli);
        const QColor px = rendered.pixelColor(32, 18);
        CHECK(std::abs(px.red() - int(expCli[0])) <= 1);
        CHECK(std::abs(px.green() - int(expCli[1])) <= 1);
        CHECK(std::abs(px.blue() - int(expCli[2])) <= 1);
    }

    return Check::result();
}
