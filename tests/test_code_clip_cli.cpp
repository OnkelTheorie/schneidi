// SPDX-License-Identifier: AGPL-3.0-only
// The edit op 'code' (0.30, cli/EditOpsCode.cpp): new clip, change of script/values/pictures/seed, a failing script
// changes nothing and names its line, wrong arguments, notes (params, ms, still times), info round trip, frames and
// render show the scene, the same file on another computer does not run it (check, info, render say so) until
// trust_custom_code, help and guide name it.
#include "cli/Commands.h"
#include "cli/Guide.h"
#include "core/CodeTrust.h"
#include "core/ProjectFile.h"
#include "engine/picture/CodeScene.h"

#include "check.h"

#include <QDir>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QTemporaryDir>

#include <clocale>

namespace {

QString g_project, g_out;
int g_frame = 0;

QJsonObject run(const QString& name, const QJsonObject& raw, QString* error = nullptr)
{
    const Cli::Command* cmd = Cli::find(name);
    Cli::Context ctx;
    try {
        return cmd->run(Cli::normalize(*cmd, raw), ctx);
    } catch (const Cli::Error& e) {
        if (error) *error = e.code + ": " + e.message;
        else {
            std::printf("       unexpected error %s: %s\n", qPrintable(e.code), qPrintable(e.message));
            CHECK(false);
        }
        return {};
    }
}
QJsonObject edit(const QJsonObject& op, const QJsonObject& extra = {}, QString* error = nullptr)
{
    QJsonObject a{{"project", g_project}, {"ops", QJsonArray{op}}};
    for (auto it = extra.begin(); it != extra.end(); ++it) a[it.key()] = it.value();
    return run("edit", a, error);
}
QString refused(const QJsonObject& op)
{
    QString error;
    edit(op, {}, &error);
    if (error.isEmpty()) std::printf("       not refused: %s\n", QJsonDocument(op).toJson(QJsonDocument::Compact).constData());
    return error;
}
QJsonObject noteOf(const QJsonObject& answer)
{
    for (const QJsonValue& v : answer["notes"].toArray())
        if (v.toObject().contains("code")) return v.toObject();
    std::printf("       no note: %s\n", QJsonDocument(answer).toJson(QJsonDocument::Compact).left(600).constData());
    return {};
}
QColor pixel(int frame, int x = 80, int y = 45)
{
    const QJsonObject r = run("frames", {{"source", g_project}, {"out", QDir(g_out).filePath(QString("f%1").arg(++g_frame))}, {"width", 160}, {"at", QJsonArray{frame}}});
    const QImage img(r["frames"].toArray().first().toObject()["file"].toString());
    return img.isNull() ? QColor() : img.pixelColor(x, y);
}
bool near(const QColor& c, const QColor& d)
{
    const bool ok = std::abs(c.red() - d.red()) < 16 && std::abs(c.green() - d.green()) < 16 && std::abs(c.blue() - d.blue()) < 16;
    if (!ok) std::printf("       %s, expected %s\n", qPrintable(c.name()), qPrintable(d.name()));
    return ok;
}
QJsonObject clipInfo(int id)
{
    const QJsonObject info = run("info", {{"project", g_project}});
    std::function<QJsonObject(const QJsonValue&)> find = [&](const QJsonValue& v) -> QJsonObject {
        if (v.isArray()) {
            for (const QJsonValue& x : v.toArray())
                if (const QJsonObject o = find(x); !o.isEmpty()) return o;
        } else if (v.isObject()) {
            const QJsonObject o = v.toObject();
            if (o["id"].toInt() == id && o.contains("kind")) return o;
            for (const QJsonValue& x : o)
                if (const QJsonObject f = find(x); !f.isEmpty()) return f;
        }
        return {};
    };
    return find(info);
}

const QString kScript = "// Wipe\nconst params = {tint: '#ff0000', speed: {type: 'number', default: 1, min: 0.5, max: 4}};\n"
                        "function draw(ctx, t, w, h, input) {\n  ctx.fillStyle = input.tint;\n"
                        "  ctx.fillRect(0, 0, w * Math.min(1, t * input.speed / 2), h);\n}";

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QGuiApplication app(argc, argv);
    std::setlocale(LC_NUMERIC, "C");
    Check::initApp("code_clip_cli");
    Check::initEngine();
    QSettings().remove("trust");
    QTemporaryDir dir;
    g_out = dir.path();
    g_project = dir.filePath("p.schneidi");
    run("new", {{"project", g_project}, {"width", 320}, {"height", 180}, {"fps", 25}});
    if (!Picture::CodeScene::available()) {
        CHECK(refused({{"op", "code"}, {"code", kScript}}).startsWith("NOT_AVAILABLE"));
        return Check::fails() ? 1 : Check::kSkip;
    }

    // New clip: the note names it, its params and the time per picture
    const QJsonObject made = noteOf(edit({{"op", "code"}, {"code", kScript}, {"at", 0}, {"duration", "4s"}}));
    const int id = made["code"].toInt();
    CHECK(id > 0);
    CHECK(made.contains("ms_per_frame"));
    CHECK_EQ(made["params"].toArray().size(), 2);
    CHECK_EQ(made["still"].toArray().size(), 1); // full after 2 of 4 s
    CHECK(near(pixel(25, 60), Qt::red));
    CHECK(near(pixel(25, 100), Qt::black));
    CHECK(near(pixel(60, 150), Qt::red));

    CHECK(!QJsonDocument(run("check", {{"source", g_project}})).toJson().contains("without a cut")); // it moves by itself
    CHECK(!QJsonDocument(edit({{"op", "code"}, {"clip", id}, {"file", [&] {
        QFile f(dir.filePath("same.js"));
        if (f.open(QIODevice::WriteOnly)) f.write(kScript.toUtf8());
        return f.fileName();
    }()}})).toJson().contains("read as 'media'")); // its own key

    // Values: only these change; null = the default again
    edit({{"op", "code"}, {"clip", id}, {"values", QJsonObject{{"tint", "#0000ff"}, {"speed", 2}}}});
    CHECK(near(pixel(20, 120), Qt::blue));
    edit({{"op", "code"}, {"clip", id}, {"values", QJsonObject{{"tint", QJsonValue::Null}}}});
    CHECK(near(pixel(20, 120), Qt::red));
    CHECK(refused({{"op", "code"}, {"clip", id}, {"values", QJsonObject{{"tinte", "#fff"}}}}).contains("only: tint, speed"));
    CHECK(refused({{"op", "code"}, {"clip", id}, {"values", QJsonObject{{"speed", 9}}}}).contains("0.5..4"));
    CHECK(refused({{"op", "code"}, {"clip", id}, {"values", QJsonObject{{"speed", "fast"}}}}).contains("must be a number"));

    // info shows what the op takes, and takes it back
    QJsonObject shown = clipInfo(id);
    CHECK_EQ(shown["kind"].toString(), QString("code"));
    QJsonObject code = shown["code"].toObject();
    CHECK_EQ(code["code"].toString(), kScript);
    CHECK_EQ(code["values"].toObject()["speed"].toDouble(), 2.0);
    CHECK_EQ(code["params"].toArray().size(), 2);
    CHECK(!code.contains("untrusted"));

    // A failing script: refused with its line, nothing changed
    const auto bytes = [] {
        QFile f(g_project);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    };
    const QByteArray before = bytes();
    CHECK(refused({{"op", "code"}, {"clip", id}, {"code", "function draw(ctx) {\n  ctx.fillStyle = '#fff';\n  oops();\n}"}}).contains("line 3"));
    CHECK(refused({{"op", "code"}, {"code", "function draw(ctx) {\n  let = ;\n}"}}).contains("line 2"));
    CHECK(refused({{"op", "code"}, {"at", 0}, {"duration", "4s"}, {"code", "function draw(ctx, t) {\n  if (t > 3)\n    late();\n}"}}).contains("line 3")); // only late in the clip
    CHECK(refused({{"op", "code"}}).contains("needs code"));
    CHECK(refused({{"op", "code"}, {"code", "x"}, {"file", "y.js"}}).contains("not both"));
    CHECK(refused({{"op", "code"}, {"file", dir.filePath("none.js")}}).startsWith("NOT_FOUND"));
    CHECK(refused({{"op", "code"}, {"clip", id}, {"images", QJsonObject{{"a", dir.filePath("none.png")}}}}).startsWith("NOT_FOUND"));
    CHECK(refused({{"op", "code"}, {"clip", 9999}, {"seed", 2}}).size() > 0);
    CHECK(refused({{"op", "title"}, {"kind", "code"}}).contains("its own op: code"));
    Picture::CodeScene::setTimeLimit(200);
    CHECK(refused({{"op", "code"}, {"code", "function draw() { while (true) {} }"}}).contains("stopped after"));
    Picture::CodeScene::setTimeLimit(2000);
    CHECK_EQ(bytes(), before);

    // From a file, with a picture and a seed
    QImage logo(40, 40, QImage::Format_RGB32);
    logo.fill(QColor(0, 255, 0));
    CHECK(logo.save(dir.filePath("logo.png")));
    QFile script(dir.filePath("s.js"));
    CHECK(script.open(QIODevice::WriteOnly) && script.write("function draw(ctx, t, w, h) { ctx.drawImage('logo', 0, 0, w, h); }") > 0);
    script.close();
    const QJsonObject second = noteOf(edit({{"op", "code"}, {"file", script.fileName()}, {"at", "4s"}, {"duration", "1s"}, {"seed", 5},
                                            {"images", QJsonObject{{"logo", dir.filePath("logo.png")}}}}));
    CHECK(near(pixel(110), QColor(0, 255, 0)));
    code = clipInfo(second["code"].toInt())["code"].toObject();
    CHECK(code["seed"].toInt() == 5 && code["images"].toObject()["logo"].toString().endsWith("logo.png"));

    // The answer of an edit does not repeat the whole script
    const QString longScript = kScript + "\n//" + QString(3000, 'x');
    const QByteArray answer = QJsonDocument(edit({{"op", "code"}, {"clip", id}, {"code", longScript}})).toJson();
    if (!CHECK(!answer.contains("xxxx"))) std::printf("%s\n", answer.left(6000).constData());
    edit({{"op", "code"}, {"clip", id}, {"code", kScript}});

    // Rendered into a file: the script's picture
    const QString out = dir.filePath("o.mp4");
    const QJsonObject rendered = run("render", {{"project", g_project}, {"out", out}});
    CHECK(!rendered.contains("code_errors") && !rendered.contains("skipped_effects"));
    const auto fileColor = [&](const QString& file) {
        const QJsonObject r = run("frames", {{"source", file}, {"out", QDir(g_out).filePath(QString("m%1").arg(++g_frame))}, {"width", 160}, {"at", QJsonArray{"1s"}}});
        return QImage(r["frames"].toArray().first().toObject()["file"].toString()).pixelColor(80, 45);
    };
    CHECK(near(fileColor(out), Qt::red));

    // A picture gone since: check names the clip, render its error (the op itself refuses such a script)
    CHECK(!QJsonDocument(run("check", {{"source", g_project}})).toJson().contains("code_error"));
    CHECK(QFile::rename(dir.filePath("logo.png"), dir.filePath("away.png")));
    CHECK(QJsonDocument(run("check", {{"source", g_project}})).toJson().contains("code_error"));
    CHECK_EQ(run("render", {{"project", g_project}, {"out", dir.filePath("gone.mp4")}})["code_errors"].toArray().size(), 1);
    CHECK(QFile::rename(dir.filePath("away.png"), dir.filePath("logo.png")));
    CHECK(!run("render", {{"project", g_project}, {"out", dir.filePath("back.mp4")}}).contains("code_errors")); // forgotten

    // Another computer: kept, not run, said everywhere; sending the same code back does not make it the caller's
    CodeTrust::resetForTests();
    QSettings().remove("trust");
    CHECK(pixel(60).red() < 100);
    CHECK(clipInfo(id)["code"].toObject()["untrusted"].toBool());
    const QJsonObject held = run("render", {{"project", g_project}, {"out", dir.filePath("held.mp4")}});
    CHECK_EQ(held["skipped_effects"].toArray().first().toObject()["reason"].toString(), QString("untrusted"));
    CHECK(QJsonDocument(run("check", {{"source", g_project}})).toJson().contains("custom_code_untrusted"));
    CHECK(noteOf(edit({{"op", "code"}, {"clip", id}, {"code", kScript}}))["untrusted"].toBool());
    CHECK(pixel(60).red() < 100);
    // The user said yes
    run("render", {{"project", g_project}, {"out", dir.filePath("yes.mp4")}, {"trust_custom_code", true}});
    CHECK(near(fileColor(dir.filePath("yes.mp4")), Qt::red));
    CodeTrust::resetForTests(); // the next run: remembered for the file
    CHECK(near(pixel(60), Qt::red));

    // Help and guide
    const QJsonObject help = run("help", {{"command", "edit"}, {"op", "code"}});
    CHECK(QJsonDocument(help).toJson().contains("function draw(ctx, t, w, h, input)"));
    CHECK(Cli::Guide::topics().contains("code"));
    CHECK(Cli::Guide::text("code").contains("Show the thing the sentence is about"));
    return Check::result();
}
